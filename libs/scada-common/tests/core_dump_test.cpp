// A limited child makes itself non-dumpable (D-418). In a forked child: the
// test process itself stays dumpable, which LeakSanitizer needs to stop its
// threads at the end.

#include "scada/common/core_dump.h"

#include "scada/common/status.h"

#include <gtest/gtest.h>
#include <linux/prctl.h>
#include <sys/prctl.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cerrno>

namespace scada {
namespace {

// The child's exit statuses.
constexpr int UNDUMPABLE = 0;
constexpr int REFUSED = 1;
constexpr int STILL_DUMPABLE = 2;

// fork's process id type, named without a header the checker maps to it.
using Pid = decltype(::fork());

// The forked child's whole life: it never returns to the test.
[[noreturn]] void forbid_in_child() {
    if (!forbid_core_dump().ok()) {
        ::_exit(REFUSED);
    }
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): prctl has no other form
    ::_exit(::prctl(PR_GET_DUMPABLE, 0, 0, 0, 0) == 0 ? UNDUMPABLE
                                                      : STILL_DUMPABLE);
}

// Reaps the child, retrying only on EINTR; returns waitpid's result.
Pid reap(Pid child, int& status) {
    Pid reaped = ::waitpid(child, &status, 0);
    while (reaped < 0 && errno == EINTR) {
        reaped = ::waitpid(child, &status, 0);
    }
    return reaped;
}

TEST(CoreDump, ForbiddingACoreDumpMakesTheProcessNonDumpable) {
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): prctl has no other form
    ASSERT_EQ(::prctl(PR_GET_DUMPABLE, 0, 0, 0, 0), 1);
    const auto child = ::fork();
    ASSERT_GE(child, 0);
    if (child == 0) {
        forbid_in_child();
    }
    int status = 0;
    ASSERT_EQ(reap(child, status), child);
    ASSERT_TRUE(WIFEXITED(status)) << status;
    EXPECT_EQ(WEXITSTATUS(status), UNDUMPABLE);
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): prctl has no other form
    EXPECT_EQ(::prctl(PR_GET_DUMPABLE, 0, 0, 0, 0), 1);
}

}  // namespace
}  // namespace scada
