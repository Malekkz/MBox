// The heap probe of the counted drivers (#400, D-261; #485, D-282). The
// one-arena memory gate held the size of the brk mapping equal change to
// change; with the drop-in's MALLOC_TOP_PAD_ and MALLOC_TRIM_THRESHOLD_ the
// C library keeps up to 128 KiB free at the heap's top untrimmed, so that
// size can move within that band with nothing more in use. The probe gives
// the bytes in use, which do not, and with VmSize of the same moment the
// retained memory the deployed settle gates hold (D-282, #485).

#include "heap_probe.h"

#include "scada/common/fd.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <charconv>
#include <cstddef>
#include <cstdio>
#include <memory>
#include <span>
#include <string_view>
#include <system_error>

#include <fcntl.h>
#include <malloc.h>
#include <pthread.h>
#include <signal.h>  // NOLINT(modernize-deprecated-headers): POSIX signal functions are declared here, not in <csignal>
#include <stdio.h>  // NOLINT(modernize-deprecated-headers): fileno is POSIX's, declared here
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

// Room for the longest line: the prefix and seven figures of 20 digits.
constexpr std::size_t LINE_BYTES = 384;

// /proc/self/status, about 1.5 KiB.
constexpr std::size_t STATUS_BYTES = std::size_t{8} * 1024;

// The process's VmSize in kB from /proc/self/status, read into a buffer on
// the stack; 0 when it could not be read.
std::size_t vm_size_kib() noexcept {
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): open has no other form
    const Fd status(::open("/proc/self/status", O_RDONLY | O_CLOEXEC));
    if (!status.valid()) {
        return 0;
    }
    std::array<char, STATUS_BYTES> buffer{};
    std::size_t used = 0;
    while (used < buffer.size()) {
        const ssize_t got =
            ::read(status.get(), buffer.data() + used, buffer.size() - used);
        if (got < 0 && errno == EINTR) {
            continue;
        }
        if (got <= 0) {
            break;
        }
        used += static_cast<std::size_t>(got);
    }
    const std::string_view text(buffer.data(), used);
    constexpr std::string_view KEY = "\nVmSize:";
    const std::size_t found = text.find(KEY);
    if (found == std::string_view::npos) {
        return 0;
    }
    std::string_view rest = text.substr(found + KEY.size());
    rest.remove_prefix(std::min(rest.find_first_not_of(" \t"), rest.size()));
    std::size_t kib = 0;
    const std::from_chars_result read =
        std::from_chars(rest.data(), rest.data() + rest.size(), kib);
    return read.ec == std::errc{} ? kib : 0;
}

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

sigset_t probe_signals() noexcept {
    sigset_t signals;
    ::sigemptyset(&signals);
    ::sigaddset(&signals, SIGUSR2);
    return signals;
}

}  // namespace

void HeapProbe::FileCloser::operator()(std::FILE* file) const noexcept {
    // Nothing to do on an error: the stream is gone either way.
    // NOLINTNEXTLINE(cppcoreguidelines-owning-memory): the stream from tmpfile, owned by `info_file_` until here
    static_cast<void>(std::fclose(file));
}

std::size_t HeapProbe::arenas() noexcept {
    if (!info_file_ || !info_) {
        return 0;
    }
    std::FILE* const file = info_file_.get();
    const int descriptor = ::fileno(file);
    if (std::fseek(file, 0, SEEK_SET) != 0 || ::ftruncate(descriptor, 0) != 0 ||
        ::malloc_info(0, file) != 0 || std::fflush(file) != 0) {
        return 0;
    }
    std::array<char, INFO_BYTES>& info = *info_;
    std::size_t used = 0;
    while (used < info.size()) {
        const ssize_t got =
            ::pread(descriptor, info.data() + used, info.size() - used,
                    static_cast<off_t>(used));
        if (got < 0 && errno == EINTR) {
            continue;
        }
        if (got < 0) {
            return 0;
        }
        if (got == 0) {
            break;
        }
        used += static_cast<std::size_t>(got);
    }
    // A report that filled the buffer may list more heaps past its end.
    if (used == info.size()) {
        return 0;
    }
    const std::string_view text(info.data(), used);
    constexpr std::string_view HEAP = "<heap nr=";
    std::size_t count = 0;
    for (std::size_t found = text.find(HEAP); found != std::string_view::npos;
         found = text.find(HEAP, found + HEAP.size())) {
        ++count;
    }
    return count;
}

void HeapProbe::answer() noexcept {
    Line line;
    line.text(HEAP_PROBE_PREFIX);
    if constexpr (HAS_MALLINFO2) {
        // The allocator's figures and VmSize first, of one moment; the
        // arenas after, from a report that takes the arenas' locks.
        const struct mallinfo2 figures = ::mallinfo2();
        const std::size_t vm_size = vm_size_kib();
        line.number(figures.uordblks);
        line.text(" B, held ");
        line.number(figures.arena - figures.keepcost);
        line.text(" B, arena ");
        line.number(figures.arena);
        line.text(" B, free top ");
        line.number(figures.keepcost);
        line.text(" B, free ");
        line.number(figures.fordblks);
        line.text(" B, VmSize ");
        line.number(vm_size);
        line.text(" kB, arenas ");
        line.number(arenas());
        line.text("\n");
    } else {
        line.text("unavailable\n");
    }
    line.write();
}

HeapProbe::HeapProbe()
    : stream_buffer_(std::make_unique<std::array<char, INFO_BYTES>>()),
      info_(std::make_unique<std::array<char, INFO_BYTES>>()),
      info_file_(std::tmpfile()) {
    // Fully buffered on the probe's own buffer, so that malloc_info's
    // writes allocate nothing; an error leaves the arenas uncounted (0),
    // which fails the gates.
    if (info_file_ && std::setvbuf(info_file_.get(), stream_buffer_->data(),
                                   _IOFBF, stream_buffer_->size()) != 0) {
        info_file_.reset();
    }
    // The probe's thread starts with every signal blocked, so that none the
    // driver handles itself (SIGTERM, read from its signalfd) is delivered
    // to it; then this thread, which starts every other one, keeps SIGUSR2
    // blocked only.
    sigset_t all;
    ::sigfillset(&all);
    sigset_t before;
    static_cast<void>(::pthread_sigmask(SIG_BLOCK, &all, &before));
    // A small stack of its own, not the default 8 MiB, so that the probe
    // moves no memory gate's VmPeak (the lead's ruling on #485): at least
    // PROBE_STACK_BYTES and the system's minimum, 128 KiB on ARM64. A probe
    // that did not start answers nothing, which fails the gates.
    pthread_attr_t attributes;
    if (::pthread_attr_init(&attributes) == 0) {
        const long minimum = ::sysconf(_SC_THREAD_STACK_MIN);
        const std::size_t stack = std::max(
            PROBE_STACK_BYTES,
            minimum > 0 ? static_cast<std::size_t>(minimum) : std::size_t{0});
        started_ =
            ::pthread_attr_setstacksize(&attributes, stack) == 0 &&
            ::pthread_create(&thread_, &attributes, &HeapProbe::run, this) == 0;
        static_cast<void>(::pthread_attr_destroy(&attributes));
    }
    const sigset_t signals = probe_signals();
    static_cast<void>(::pthread_sigmask(SIG_SETMASK, &before, nullptr));
    static_cast<void>(::pthread_sigmask(SIG_BLOCK, &signals, nullptr));
}

void* HeapProbe::run(void* self) noexcept {
    auto* const probe = static_cast<HeapProbe*>(self);
    const sigset_t wanted = probe_signals();
    while (!probe->stop_.load()) {
        int signal_number = 0;
        if (::sigwait(&wanted, &signal_number) != 0 || probe->stop_.load()) {
            continue;
        }
        probe->answer();
    }
    return nullptr;
}

HeapProbe::~HeapProbe() {
    if (!started_) {
        return;
    }
    stop_.store(true);
    // Wakes the probe's sigwait; it sees the stop and ends.
    static_cast<void>(::pthread_kill(thread_, SIGUSR2));
    static_cast<void>(::pthread_join(thread_, nullptr));
}

}  // namespace scada::driver::test
