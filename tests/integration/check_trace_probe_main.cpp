// A program that does what a check mode must never do (conformance test
// 22): opens a socket, makes an ioctl and opens a file to write. The
// tracer's own test traces it and must see each.

#include <fcntl.h>
#include <sys/ioctl.h>
#include <sys/socket.h>

int main() {
    const int socket_fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    winsize size{};
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg,misc-include-cleaner): ioctl has no other form; TIOCGWINSZ comes through <sys/ioctl.h>
    (void)::ioctl(1, TIOCGWINSZ, &size);
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): open has no other form
    const int written = ::open("/dev/null", O_WRONLY | O_CLOEXEC);
    return socket_fd >= 0 && written >= 0 ? 0 : 1;
}
