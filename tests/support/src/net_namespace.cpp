#include "scada/test/net_namespace.h"

#include <arpa/inet.h>
#include <fcntl.h>
#include <gtest/gtest.h>
#include <net/if.h>
#include <netinet/in.h>
#include <sched.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>

#include <algorithm>
#include <bit>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <span>
#include <string>
#include <string_view>
#include <system_error>

namespace scada::test {

namespace {

constexpr const char* THIS_THREAD = "/proc/thread-self/ns/net";

// The calling thread's network namespace file, open, or -1.
int open_this_thread_network() {
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg,hicpp-vararg): open has no other form
    return ::open(THIS_THREAD, O_RDONLY | O_CLOEXEC);
}

// Whether a test of this program has started. A test that has not run yet
// counts as passed in gtest's totals, so its start time is what tells.
bool any_test_started() {
    const ::testing::UnitTest& tests = *::testing::UnitTest::GetInstance();
    for (int suite_index = 0; suite_index < tests.total_test_suite_count();
         ++suite_index) {
        const ::testing::TestSuite& suite = *tests.GetTestSuite(suite_index);
        for (int test_index = 0; test_index < suite.total_test_count();
             ++test_index) {
            if (suite.GetTestInfo(test_index)->result()->start_timestamp() !=
                0) {
                return true;
            }
        }
    }
    return false;
}

constexpr std::string_view LOOPBACK = "lo";
// NOLINTBEGIN(misc-include-cleaner): reached through <sys/ioctl.h>
constexpr unsigned long GET_FLAGS = SIOCGIFFLAGS;
constexpr unsigned long SET_FLAGS = SIOCSIFFLAGS;
constexpr unsigned long SET_ADDRESS = SIOCSIFADDR;
constexpr unsigned long SET_NETMASK = SIOCSIFNETMASK;
// NOLINTEND(misc-include-cleaner)
constexpr std::uint32_t ALL_ONES = 0xFFFF'FFFFU;

NamespaceId id_of(const char* path) {
    struct stat status {};
    if (::stat(path, &status) != 0) {
        return {};
    }
    return {.device = status.st_dev, .inode = status.st_ino};
}

// `ifreq` for interface `name`, which fits: at most IFNAMSIZ - 1 bytes.
ifreq request_for(std::string_view name) {
    ifreq request{};
    // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-array-to-pointer-decay): the name array of the kernel's struct
    std::copy_n(name.data(), std::min(name.size(), std::size_t{IFNAMSIZ - 1}),
                std::begin(request.ifr_name));
    return request;
}

sockaddr ipv4(std::uint32_t network_order) {
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = network_order;
    return std::bit_cast<sockaddr>(address);
}

}  // namespace

NamespaceId this_thread_network() {
    return id_of(THIS_THREAD);
}

bool network_in_use(NamespaceId wanted) {
    std::error_code error;
    for (const std::filesystem::directory_entry& process :
         std::filesystem::directory_iterator("/proc", error)) {
        const std::string name = process.path().filename().string();
        if (name.empty() ||
            !std::all_of(name.begin(), name.end(), [](char each) {
                return each >= '0' && each <= '9';
            })) {
            continue;
        }
        std::error_code task_error;
        for (const std::filesystem::directory_entry& task :
             std::filesystem::directory_iterator(process.path() / "task",
                                                 task_error)) {
            const std::string path = (task.path() / "ns" / "net").string();
            if (id_of(path.c_str()) == wanted) {
                return true;
            }
        }
    }
    return false;
}

PrivateNetwork::PrivateNetwork(std::span<const std::string_view> addresses)
    : before_(open_this_thread_network()),
      open_error_(before_.valid() ? 0 : errno),
      before_id_(this_thread_network()) {
    if (!before_.valid()) {
        fail(NetworkEntry::FAILED, "cannot open the current namespace",
             open_error_);
        return;
    }
    if (::unshare(CLONE_NEWNET) != 0) {
        const int number = errno;
        // EPERM: no CAP_SYS_ADMIN or a seccomp filter; EINVAL: a kernel
        // without network namespaces. Nothing to test then.
        fail(number == EPERM || number == EINVAL || number == ENOSYS
                 ? NetworkEntry::NOT_PERMITTED
                 : NetworkEntry::FAILED,
             "unshare(CLONE_NEWNET)", number);
        return;
    }
    left_ = true;
    const Fd requests(::socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0));
    if (!requests.valid()) {
        fail(NetworkEntry::FAILED, "socket", errno);
        return;
    }
    const int socket_fd = requests.get();
    // One request at a time on the one socket.
    const auto configure = [&]() -> bool {
        ifreq flags = request_for(LOOPBACK);
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): ioctl has no other form
        if (::ioctl(socket_fd, GET_FLAGS, &flags) != 0) {
            fail(NetworkEntry::FAILED, "SIOCGIFFLAGS lo", errno);
            return false;
        }
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-union-access,hicpp-signed-bitwise): the kernel's union; IFF_UP is a flag bit
        flags.ifr_flags = static_cast<short>(flags.ifr_flags | IFF_UP);
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): ioctl has no other form
        if (::ioctl(socket_fd, SET_FLAGS, &flags) != 0) {
            fail(NetworkEntry::FAILED, "SIOCSIFFLAGS lo up", errno);
            return false;
        }
        // Each address on an alias of its own, `lo:1` on, as a /32.
        for (std::size_t index = 0; index < addresses.size(); ++index) {
            const std::string text(addresses[index]);
            in_addr parsed{};
            if (::inet_pton(AF_INET, text.c_str(), &parsed) != 1) {
                fail(NetworkEntry::FAILED, "not an IPv4 address: " + text, 0);
                return false;
            }
            const std::string alias =
                std::string(LOOPBACK) + ":" + std::to_string(index + 1);
            ifreq address = request_for(alias);
            // NOLINTNEXTLINE(cppcoreguidelines-pro-type-union-access): the kernel's union
            address.ifr_addr = ipv4(parsed.s_addr);
            // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): ioctl has no other form
            if (::ioctl(socket_fd, SET_ADDRESS, &address) != 0) {
                fail(NetworkEntry::FAILED, "SIOCSIFADDR " + alias, errno);
                return false;
            }
            ifreq mask = request_for(alias);
            // NOLINTNEXTLINE(cppcoreguidelines-pro-type-union-access): the kernel's union
            mask.ifr_netmask = ipv4(htonl(ALL_ONES));
            // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): ioctl has no other form
            if (::ioctl(socket_fd, SET_NETMASK, &mask) != 0) {
                fail(NetworkEntry::FAILED, "SIOCSIFNETMASK " + alias, errno);
                return false;
            }
        }
        return true;
    };
    if (!configure()) {
        return;
    }
    id_ = this_thread_network();
    entry_ = NetworkEntry::ENTERED;
}

PrivateNetwork::~PrivateNetwork() {
    if (!left_) {
        return;
    }
    const int back = ::setns(before_.get(), CLONE_NEWNET);
    const int number = errno;
    if (back != 0 || this_thread_network() != before_id_) {
        // Every process started from here on would be in the private
        // namespace, and a test would pass or fail for the wrong reason.
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg,hicpp-vararg): the one way to write to stderr before abort
        static_cast<void>(std::fprintf(
            stderr,
            "PrivateNetwork: cannot go back to the earlier network "
            "namespace: %s\n",
            back != 0 ? std::generic_category().message(number).c_str()
                      : "setns left the thread elsewhere"));
        std::abort();
    }
}

void exit_as_skipped_if_not_permitted(const PrivateNetwork& network) {
    if (network.entry() != NetworkEntry::NOT_PERMITTED) {
        return;
    }
    if (any_test_started()) {
        ADD_FAILURE() << "no network namespace here: " << network.why()
                      << " (not skipped: a test of this program already ran)";
        return;
    }
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg,hicpp-vararg): the one way to write to stderr before _Exit
    static_cast<void>(std::fprintf(stderr,
                                   "skipped: no network namespace here: %s\n",
                                   network.why().c_str()));
    static_cast<void>(std::fflush(stdout));
    std::_Exit(SKIP_EXIT_STATUS);
}

void PrivateNetwork::fail(NetworkEntry entry, std::string_view what,
                          int number) {
    entry_ = entry;
    why_ = std::string(what);
    if (number != 0) {
        why_ += ": " + std::generic_category().message(number);
    }
    if (left_) {
        if (::setns(before_.get(), CLONE_NEWNET) == 0) {
            left_ = false;
        } else {
            // Still in the new namespace: a test fails, never skips.
            entry_ = NetworkEntry::FAILED;
            why_ += "; and cannot go back: " +
                    std::generic_category().message(errno);
        }
    }
}

}  // namespace scada::test
