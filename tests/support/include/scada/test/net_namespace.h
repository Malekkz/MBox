#ifndef SCADA_TEST_NET_NAMESPACE_H
#define SCADA_TEST_NET_NAMESPACE_H

// Test support: a private network namespace with addresses of a test's own.
// Linux only.
//
// A process test that needs a peer at a non-loopback address (validation
// refuses loopback hosts, CF-622) runs its processes in a network namespace
// of its own: the documentation addresses it gives the simulators exist
// there and nowhere else, and nothing the test does is seen by the host's
// network (decision D-293). A process inherits the namespace of the thread
// that starts it, so a test enters the namespace before it starts any
// process and leaves it after the last one has ended.

#include "scada/common/fd.h"

#include <cstdint>
#include <span>
#include <string>
#include <string_view>

namespace scada::test {

// A network namespace's identity: the device and inode of its nsfs file.
struct NamespaceId {
    std::uint64_t device = 0;
    std::uint64_t inode = 0;

    friend bool operator==(const NamespaceId&, const NamespaceId&) = default;
};

// How entering a private network went.
enum class NetworkEntry : std::uint8_t {
    // In the new namespace, `lo` up and every address on it.
    ENTERED,
    // The kernel would not make a namespace for this caller (no
    // CAP_SYS_ADMIN, a seccomp filter, or no network namespaces at all): a
    // test skips. The caller is where it was.
    NOT_PERMITTED,
    // Anything else: a test fails. The caller is where it was.
    FAILED
};

// The exit status CTest takes as "skipped" (SKIP_RETURN_CODE 77): a test
// program that cannot have a network namespace here ends with it before any
// test runs, so that no other outcome is ever read as a skip.
inline constexpr int SKIP_EXIT_STATUS = 77;

// The network namespace of the calling thread; device and inode 0 if it
// cannot be read.
[[nodiscard]] NamespaceId this_thread_network();

// True if a thread of any process is in network namespace `wanted`. Threads
// that end while it looks are skipped.
[[nodiscard]] bool network_in_use(NamespaceId wanted);

// Moves the calling thread into a new network namespace for the object's
// life. Create and destroy it on the same thread, before the test starts a
// process and after the last one has ended.
class PrivateNetwork {
public:
    // Enters a new network namespace, brings `lo` up and puts each of
    // `addresses` (IPv4, dotted decimal) on it as a /32. `entry()` says
    // how it went; on anything but ENTERED the thread is where it was.
    explicit PrivateNetwork(std::span<const std::string_view> addresses);
    // Puts the calling thread back in the namespace it was in before. If it
    // cannot, every process started afterwards would be in the private
    // namespace, so it writes the reason to standard error and aborts.
    ~PrivateNetwork();
    PrivateNetwork(const PrivateNetwork&) = delete;
    PrivateNetwork& operator=(const PrivateNetwork&) = delete;
    PrivateNetwork(PrivateNetwork&&) = delete;
    PrivateNetwork& operator=(PrivateNetwork&&) = delete;

    [[nodiscard]] NetworkEntry entry() const noexcept { return entry_; }
    // Why the entry is not ENTERED, with the system's reason; empty if it
    // is.
    [[nodiscard]] const std::string& why() const noexcept { return why_; }
    // The new namespace; zero unless ENTERED.
    [[nodiscard]] NamespaceId id() const noexcept { return id_; }

private:
    // Fills `why_` with `what` and the reason for `number`, and goes back
    // to the earlier namespace if it had left it.
    void fail(NetworkEntry entry, std::string_view what, int number);

    Fd before_;              // the earlier namespace's file
    int open_error_;         // errno of opening it, taken before anything else
    NamespaceId before_id_;  // and its identity
    bool left_ = false;
    NetworkEntry entry_ = NetworkEntry::FAILED;
    std::string why_;
    NamespaceId id_;
};

// If `network` is NOT_PERMITTED and no test of this program has run yet,
// writes why to standard error and ends the program with SKIP_EXIT_STATUS,
// so that a skip can never hide a failure. If a test has already run, the
// skip would discard its result, so it records a failure with the same
// reason instead and returns. Otherwise returns. Called from
// SetUpTestSuite.
void exit_as_skipped_if_not_permitted(const PrivateNetwork& network);

}  // namespace scada::test

#endif  // SCADA_TEST_NET_NAMESPACE_H
