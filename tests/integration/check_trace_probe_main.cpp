// A program that does what a check mode must never do (conformance test
// 22), for the tracer's own test. With no argument it opens a socket, makes
// an ioctl and opens a file to write. With one, it does one thing more
// quietly: it opens a device or a file outside the allowlist to read, by
// one of the spellings of the review of PR 260 (S1), reads its standard
// input, or makes a prctl other than the check's one (D-418); `open <path>`
// opens that file to read. It exits 0 when what it tried worked, so that the
// test knows the tracer had something to see.

#include <fcntl.h>
#include <linux/prctl.h>
#include <sys/ioctl.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <unistd.h>

#include <array>
#include <cstddef>
#include <span>
#include <string_view>

namespace {

constexpr int DID_NOT_WORK = 1;

// open(2) to read.
int open_to_read(const char* path) {
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): open has no other form
    return ::open(path, O_RDONLY | O_CLOEXEC);
}

int quiet(std::string_view what) {
    if (what == "double-slash") {
        return open_to_read("//dev/null") >= 0 ? 0 : DID_NOT_WORK;
    }
    if (what == "dot") {
        return open_to_read("/./dev/null") >= 0 ? 0 : DID_NOT_WORK;
    }
    if (what == "from-root") {
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): open has no other form
        const int root = ::open("/", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (root < 0) {
            return DID_NOT_WORK;
        }
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): openat has no other form
        const int null = ::openat(root, "dev/null", O_RDONLY | O_CLOEXEC);
        return null >= 0 ? 0 : DID_NOT_WORK;
    }
    if (what == "proc-fd") {
        return open_to_read("/proc/self/fd/0") >= 0 ? 0 : DID_NOT_WORK;
    }
    if (what == "sysfs") {
        return open_to_read("/sys/devices/system/cpu/online") >= 0
                   ? 0
                   : DID_NOT_WORK;
    }
    if (what == "prctl") {
        // A prctl other than the one that makes a check non-dumpable.
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): prctl has no other form
        return ::prctl(PR_SET_DUMPABLE, 1, 0, 0, 0) == 0 ? 0 : DID_NOT_WORK;
    }
    if (what == "stdin") {
        std::array<char, 1> byte{};
        return ::read(0, byte.data(), byte.size()) >= 0 ? 0 : DID_NOT_WORK;
    }
    return DID_NOT_WORK;
}

int loud() {
    const int socket_fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    winsize size{};
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg,misc-include-cleaner): ioctl has no other form; TIOCGWINSZ comes through <sys/ioctl.h>
    (void)::ioctl(1, TIOCGWINSZ, &size);
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): open has no other form
    const int written = ::open("/dev/null", O_WRONLY | O_CLOEXEC);
    return socket_fd >= 0 && written >= 0 ? 0 : DID_NOT_WORK;
}

}  // namespace

int main(int argc, char** argv) {
    const std::span<char*> arguments(argv, static_cast<std::size_t>(argc));
    if (arguments.size() > 2 && std::string_view(arguments[1]) == "open") {
        // A file the test names, opened to read.
        return open_to_read(arguments[2]) >= 0 ? 0 : DID_NOT_WORK;
    }
    return arguments.size() > 1 ? quiet(arguments[1]) : loud();
}
