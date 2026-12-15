// PrivateNetwork, the test support for a network namespace of a test's own
// (decision D-293): its addresses exist in it and nowhere else, a process
// started in it is in it, it is gone once the object and the process are,
// and a caller the kernel refuses is told so rather than failed. Needs
// root: label `root`.

#include "scada/test/net_namespace.h"

#include "scada/common/fd.h"

#include <gtest/gtest.h>

#include <fcntl.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include <array>
#include <bit>
#include <cerrno>
#include <cstdint>
#include <string>
#include <string_view>

namespace scada::test {
namespace {

// 192.0.2.10 and 192.0.2.11, documentation addresses (RFC 5737).
constexpr std::array<std::string_view, 2> ADDRESSES{"192.0.2.10", "192.0.2.11"};
constexpr std::array<std::uint32_t, 2> HOST_ORDER{0xC000'020AU, 0xC000'020BU};
constexpr std::uint16_t MODBUS_PORT = 502;

// The errno of binding a TCP socket to `host` (host order) and `port`; 0
// if it bound.
int bind_error(std::uint32_t host, std::uint16_t port) {
    const Fd socket(::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0));
    if (!socket.valid()) {
        return errno;
    }
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(port);
    address.sin_addr.s_addr = htonl(host);
    const auto any = std::bit_cast<sockaddr>(address);
    return ::bind(socket.get(), &any, sizeof any) == 0 ? 0 : errno;
}

// Expects binding each test address on the Modbus port to end in
// `expected` (0: it bound).
void expect_binds_end_in(int expected) {
    for (const std::uint32_t address : HOST_ORDER) {
        EXPECT_EQ(bind_error(address, MODBUS_PORT), expected) << address;
    }
}

// A child's body: closes its copy of `write_end` and waits until the test
// closes its own, then ends; status 0 on end of file, 1 otherwise.
[[noreturn]] void hold_until_closed(const Fd& read_end, Fd& write_end) {
    write_end.reset();
    char byte = 0;
    ssize_t got = ::read(read_end.get(), &byte, 1);
    while (got < 0 && errno == EINTR) {
        got = ::read(read_end.get(), &byte, 1);
    }
    // End of file is the test closing its end; a byte or an error is a
    // broken hold, which the test's exit check reports.
    ::_exit(got == 0 ? 0 : 1);
}

// Expects the calling thread to be in `network`, not in `host`, with the
// test addresses and `lo`'s own address there to bind.
void expect_inside(const PrivateNetwork& network, NamespaceId host) {
    EXPECT_NE(network.id(), host);
    EXPECT_EQ(this_thread_network(), network.id());
    expect_binds_end_in(0);
    // `lo` is up: its own address is there too.
    EXPECT_EQ(bind_error(0x7F00'0001U, 0), 0);
}

// Expects `child` to end with exit status 0.
void expect_ends_cleanly(pid_t child) {
    int status = 0;
    ASSERT_EQ(::waitpid(child, &status, 0), child);
    EXPECT_TRUE(WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

class NetNamespace : public ::testing::Test {
protected:
    // A kernel that refuses root a namespace ends the program with
    // SKIP_EXIT_STATUS here, before any test, so a skip never hides a
    // failure; every other outcome is the tests' own.
    static void SetUpTestSuite() {
        if (::geteuid() == 0) {
            const PrivateNetwork probe({});
            exit_as_skipped_if_not_permitted(probe);
        }
    }

    void SetUp() override {
        ASSERT_EQ(::geteuid(), 0U) << "run with sudo ctest --preset root";
    }
};

TEST_F(NetNamespace, ItsAddressesExistInItAndNowhereElse) {
    const NamespaceId host = this_thread_network();
    ASSERT_NE(host.inode, 0U);
    NamespaceId entered;
    {
        const PrivateNetwork network(ADDRESSES);
        ASSERT_EQ(network.entry(), NetworkEntry::ENTERED) << network.why();
        entered = network.id();
        expect_inside(network, host);
    }
    EXPECT_EQ(this_thread_network(), host);
    expect_binds_end_in(EADDRNOTAVAIL);
    EXPECT_FALSE(network_in_use(entered));
}

// A process started from inside is in the namespace, which lasts while the
// process does and is gone once it has ended and the object is destroyed.
TEST_F(NetNamespace, AProcessStartedInsideIsInItUntilItEnds) {
    std::array<int, 2> ends{-1, -1};
    ASSERT_EQ(::pipe2(ends.data(), O_CLOEXEC), 0);
    Fd read_end(ends[0]);
    Fd write_end(ends[1]);
    NamespaceId entered;
    pid_t child = -1;
    {
        const PrivateNetwork network(ADDRESSES);
        ASSERT_EQ(network.entry(), NetworkEntry::ENTERED) << network.why();
        entered = network.id();
        child = ::fork();
        ASSERT_GE(child, 0);
        if (child == 0) {
            hold_until_closed(read_end, write_end);
        }
    }
    read_end.reset();
    EXPECT_TRUE(network_in_use(entered));
    write_end.reset();
    expect_ends_cleanly(child);
    EXPECT_FALSE(network_in_use(entered));
}

// Without CAP_SYS_ADMIN the kernel refuses: NOT_PERMITTED, which a test
// program turns into a skip before any test, and the caller stays where it
// was.
TEST_F(NetNamespace, ACallerTheKernelRefusesIsToldSoAndStaysPut) {
    constexpr uid_t NOBODY = 65534;
    const pid_t child = ::fork();
    ASSERT_GE(child, 0);
    if (child == 0) {
        if (::setgid(NOBODY) != 0 || ::setuid(NOBODY) != 0) {
            ::_exit(2);
        }
        const NamespaceId before = this_thread_network();
        const PrivateNetwork network(ADDRESSES);
        const bool stayed = this_thread_network() == before;
        ::_exit(network.entry() == NetworkEntry::NOT_PERMITTED &&
                        !network.why().empty() && stayed
                    ? 0
                    : 1);
    }
    int status = 0;
    ASSERT_EQ(::waitpid(child, &status, 0), child);
    ASSERT_TRUE(WIFEXITED(status));
    EXPECT_EQ(WEXITSTATUS(status), 0);
}

// An address that is not one fails, and leaves the caller
// where it was; the namespace made for it is gone.
TEST_F(NetNamespace, AnAddressThatIsNotOneFailsAndGoesBack) {
    const NamespaceId host = this_thread_network();
    constexpr std::array<std::string_view, 1> BAD{"192.0.2"};
    const PrivateNetwork network(BAD);
    EXPECT_EQ(network.entry(), NetworkEntry::FAILED);
    EXPECT_NE(network.why().find("192.0.2"), std::string::npos)
        << network.why();
    EXPECT_EQ(this_thread_network(), host);
}

}  // namespace
}  // namespace scada::test
