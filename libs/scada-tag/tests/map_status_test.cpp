// scada_tag_map_status (contract 2.2, section 3.3; #117): a region of
// another process that cannot be mapped reads as missing, and the call
// shows why. The refusals are made real: an observer child lowers its own
// limit of descriptors, or of locked memory under mlockall, after it has
// mapped the owner's `proc` region, so the owner reads as up while its
// tags cannot be mapped.

#include "scada/tag/scada_tag.h"

#include "attach_fixture.h"
#include "layout.h"
#include "peer_regions.h"
#include "region_file.h"

#include <fcntl.h>
#include <gtest/gtest.h>
#include <linux/capability.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include <array>
#include <cerrno>
#include <cstdint>
#include <fstream>
#include <string>

namespace {

using scada::tag::testing::AttachFixture;

// The owner `io`'s index in the tag set of the fixture.
constexpr std::uint16_t OWNER_IO = 0;

// What the observer child saw, sent to the parent through a pipe.
struct Seen {
    int observe = -1;
    int proc_status = -1;
    std::uint8_t proc_down = 1;
    int lowered = -1;  // 0 once the limit was lowered
    int resolve = -1;
    int read = -1;
    std::uint8_t quality = 0;
    std::uint16_t flags = 0;
    int first_status = -1;
    scada_map_status first{};
    int raised = -1;  // 0 once the limit was raised again
    int resolve_again = -1;
    int read_again = -1;
    std::uint16_t flags_again = 0;
    scada_map_status second{};
};

// The limit an observer child lowers.
enum class Limit : std::uint8_t { DESCRIPTORS, LOCKED_MEMORY };

// Drops CAP_IPC_LOCK from the effective set, so that the limit of locked
// memory holds for this process even as root. 0 on success.
int drop_ipc_lock() {
    __user_cap_header_struct header{.version = _LINUX_CAPABILITY_VERSION_3,
                                    .pid = 0};
    std::array<__user_cap_data_struct, 2> data{};
    // NOLINTBEGIN(cppcoreguidelines-pro-type-vararg): syscall has no other form
    if (::syscall(SYS_capget, &header, data.data()) != 0) {
        return -1;
    }
    constexpr unsigned BITS = 32;
    data.at(CAP_IPC_LOCK / BITS).effective &= ~(1U << (CAP_IPC_LOCK % BITS));
    const long result = ::syscall(SYS_capset, &header, data.data());
    // NOLINTEND(cppcoreguidelines-pro-type-vararg)
    return result == 0 ? 0 : -1;
}

// The memory this process has locked now, in bytes, from VmLck in
// /proc/self/status; -1 if it cannot be read.
long locked_bytes() {
    std::ifstream status("/proc/self/status");
    std::string line;
    while (std::getline(status, line)) {
        if (line.starts_with("VmLck:")) {
            constexpr long BYTES_PER_KIB = 1024;
            return std::stol(line.substr(line.find_first_of("0123456789"))) *
                   BYTES_PER_KIB;
        }
    }
    return -1;
}

// Lowers `limit` so that the next region cannot be mapped, keeping the
// limits as they were in `saved`. Only an observer child calls it. 0 on
// success.
int lower(Limit limit, rlimit& saved) {
    if (limit == Limit::DESCRIPTORS) {
        // The lowest free descriptor becomes the limit: no new one fits.
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): open has no other form
        const int probe = ::open("/", O_RDONLY | O_CLOEXEC);
        if (probe < 0 || ::close(probe) != 0 ||
            ::getrlimit(RLIMIT_NOFILE, &saved) != 0) {
            return -1;
        }
        rlimit lowered = saved;
        lowered.rlim_cur = static_cast<rlim_t>(probe);
        return ::setrlimit(RLIMIT_NOFILE, &lowered);
    }
    // Every later mapping is locked, and none more may be: the limit is
    // what this child has locked now (VmLck, usually 0) plus 1 byte, since
    // mlockall needs a limit above 0, and no further page fits. What is
    // mapped now stays as it is. As root, CAP_IPC_LOCK would override the
    // limit, so it is dropped from the effective set first.
    const long locked = locked_bytes();
    if (locked < 0 || drop_ipc_lock() != 0 ||
        ::getrlimit(RLIMIT_MEMLOCK, &saved) != 0) {
        return -1;
    }
    rlimit lowered = saved;
    lowered.rlim_cur = static_cast<rlim_t>(locked) + 1;
    if (lowered.rlim_cur > saved.rlim_cur ||
        ::setrlimit(RLIMIT_MEMLOCK, &lowered) != 0) {
        return -1;
    }
    // The system call itself: the sanitizers' runtimes replace mlockall
    // and munlockall with calls that do nothing.
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): syscall has no other form
    return static_cast<int>(::syscall(SYS_mlockall, MCL_FUTURE));
}

// Gives `limit` back the value in `saved`, never more (and ends
// mlockall). 0 on success.
int restore(Limit limit, const rlimit& saved) {
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): as in `lower`
    if (limit == Limit::LOCKED_MEMORY && ::syscall(SYS_munlockall) != 0) {
        return -1;
    }
    return ::setrlimit(
        limit == Limit::DESCRIPTORS ? RLIMIT_NOFILE : RLIMIT_MEMLOCK, &saved);
}

// The steps of the observer child. Nothing here may allocate after the
// limit is lowered beyond what the library does itself.
void observe_with_limit(const scada_attach_opts& options, Limit limit,
                        Seen& seen) {
    scada_ctx* ctx = nullptr;
    seen.observe = scada_tag_observe_opts(&options, &ctx);
    if (seen.observe != SCADA_OK) {
        return;
    }
    std::uint16_t io_index = 0;
    scada_proc_status_t status{};
    seen.proc_status = scada_proc_resolve(ctx, "io", &io_index);
    if (seen.proc_status == SCADA_OK) {
        seen.proc_status = scada_proc_status(ctx, io_index, &status);
    }
    seen.proc_down = status.down;
    rlimit saved{};
    seen.lowered = lower(limit, saved);
    std::uint32_t level = SCADA_INVALID_HANDLE;
    seen.resolve = scada_tag_resolve(ctx, "plant.level", &level);
    scada_value value{};
    seen.read = scada_tag_read(ctx, level, &value);
    seen.quality = value.quality;
    seen.flags = value.quality_flags;
    seen.first_status = scada_tag_map_status(ctx, &seen.first);
    seen.raised = restore(limit, saved);
    // A resolve looks again at a region still missing (section 11.2).
    seen.resolve_again = scada_tag_resolve(ctx, "plant.level", &level);
    value = scada_value{};
    seen.read_again = scada_tag_read(ctx, level, &value);
    seen.flags_again = value.quality_flags;
    static_cast<void>(scada_tag_map_status(ctx, &seen.second));
    scada_tag_detach(ctx);
}

// Runs `observe_with_limit` in a child and returns what it saw; `reported`
// is false if the child did not report.
Seen in_child(const scada_attach_opts& options, Limit limit, bool& reported) {
    reported = false;
    Seen seen;
    std::array<int, 2> pipe{-1, -1};
    if (::pipe2(pipe.data(), O_CLOEXEC) != 0) {
        return seen;
    }
    const pid_t child = ::fork();
    if (child == 0) {
        ::close(pipe[0]);
        Seen mine;
        observe_with_limit(options, limit, mine);
        const ssize_t sent = ::write(pipe[1], &mine, sizeof(mine));
        ::_exit(sent == static_cast<ssize_t>(sizeof(mine)) ? 0 : 1);
    }
    ::close(pipe[1]);
    const ssize_t got = child > 0 ? ::read(pipe[0], &seen, sizeof(seen)) : -1;
    ::close(pipe[0]);
    int status = 0;
    reported = child > 0 && ::waitpid(child, &status, 0) == child &&
               WIFEXITED(status) && WEXITSTATUS(status) == 0 &&
               got == static_cast<ssize_t>(sizeof(seen));
    return seen;
}

class MapStatus : public AttachFixture {
protected:
    [[nodiscard]] scada_attach_opts opts() const {
        return {.base_dir = base().c_str(),
                .retain_dir = nullptr,
                .tagd_uid = std::int64_t{uid()}};
    }

    // `io` attached and beating, as the owner of plant.level.
    [[nodiscard]] scada_ctx* start_owner() {
        start_host();
        const scada_attach_opts options = opts();
        if (scada_tag_attach_opts("io", &options, &owner_) != SCADA_OK) {
            return nullptr;
        }
        static_cast<void>(scada_tag_heartbeat(owner_));
        return owner_;
    }

    [[nodiscard]] scada_ctx* owner_ctx() const { return owner_; }

    void TearDown() override {
        scada_tag_detach(owner_);
        owner_ = nullptr;
        AttachFixture::TearDown();
    }

    // The checks every refusal shares, with `error` the errno expected.
    static void expect_refused(const Seen& seen, int error) {
        ASSERT_EQ(seen.observe, SCADA_OK);
        ASSERT_EQ(seen.proc_status, SCADA_OK);
        ASSERT_EQ(seen.lowered, 0);
        expect_read_as_missing(seen);
        expect_first_refusal(seen.first_status, seen.first, error);
        ASSERT_EQ(seen.raised, 0);
        expect_mapped_again(seen, error);
    }

    // The owner is up, its tags read as missing (section 3.3).
    static void expect_read_as_missing(const Seen& seen) {
        EXPECT_EQ(seen.proc_down, 0);
        EXPECT_EQ(seen.resolve, SCADA_OK);
        EXPECT_EQ(seen.read, SCADA_OK);
        EXPECT_EQ(seen.quality, SCADA_QUALITY_BAD);
        EXPECT_NE(seen.flags & SCADA_FLAG_OWNER_DOWN, 0);
    }

    // The call shows why: the counts.
    static void expect_first_refusal(int status, const scada_map_status& got,
                                     int error) {
        EXPECT_EQ(status, SCADA_OK);
        EXPECT_GE(got.refused, 1U);
        EXPECT_GE(got.refused_now, 1U);
        EXPECT_EQ(got.reserved0, 0);
        EXPECT_EQ(got.reserved1, 0U);
        expect_latest(got, error);
    }

    // The latest refusal. A resolve asks for the owner's tags, then its
    // strings: both are refused, the latest is one of them. Which value
    // each kind gets is pinned by RefusedRegion.EveryKindHasItsValueAndIndex.
    static void expect_latest(const scada_map_status& got, int error) {
        EXPECT_EQ(got.last_errno, error);
        EXPECT_TRUE(got.last_kind == SCADA_REGION_TAGS ||
                    got.last_kind == SCADA_REGION_STRINGS)
            << int{got.last_kind};
        EXPECT_EQ(got.last_index, OWNER_IO);
        EXPECT_GT(got.last_mono_ns, 0);
    }

    // With the limit given back the region is mapped: refused now no more,
    // and the count stays. The tag was never written, so it is BAD, but no
    // longer as down.
    static void expect_mapped_again(const Seen& seen, int error) {
        EXPECT_EQ(seen.resolve_again, SCADA_OK);
        EXPECT_EQ(seen.read_again, SCADA_OK);
        EXPECT_EQ(seen.flags_again & SCADA_FLAG_OWNER_DOWN, 0);
        EXPECT_EQ(seen.second.refused_now, 0U);
        EXPECT_EQ(seen.second.refused, seen.first.refused);
        EXPECT_EQ(seen.second.last_errno, error);
    }

private:
    scada_ctx* owner_ = nullptr;
};

TEST_F(MapStatus, ADescriptorLimitIsShownAsEmfile) {
    ASSERT_NE(start_owner(), nullptr);
    bool reported = false;
    const Seen seen = in_child(opts(), Limit::DESCRIPTORS, reported);
    ASSERT_TRUE(reported);
    expect_refused(seen, EMFILE);
}

// The issue's case: a process under mlockall whose locked-memory limit has
// no room for another process's region. mmap refuses with EAGAIN.
TEST_F(MapStatus, ALockedMemoryLimitIsShownAsEagain) {
    ASSERT_NE(start_owner(), nullptr);
    bool reported = false;
    const Seen seen = in_child(opts(), Limit::LOCKED_MEMORY, reported);
    ASSERT_TRUE(reported);
    expect_refused(seen, EAGAIN);
}

TEST_F(MapStatus, ANewContextHasNoRefusal) {
    ASSERT_NE(start_owner(), nullptr);
    scada_map_status status{};
    status.refused = 1;
    EXPECT_EQ(scada_tag_map_status(owner_ctx(), &status), SCADA_OK);
    EXPECT_EQ(status.refused, 0U);
    EXPECT_EQ(status.last_errno, 0);
    EXPECT_EQ(status.last_kind, SCADA_REGION_NONE);
    EXPECT_EQ(status.last_index, 0U);
    EXPECT_EQ(status.last_mono_ns, 0);
    EXPECT_EQ(status.refused_now, 0U);
}

TEST_F(MapStatus, NullArgumentsAreInvalid) {
    ASSERT_NE(start_owner(), nullptr);
    scada_map_status status{};
    EXPECT_EQ(scada_tag_map_status(nullptr, &status), SCADA_E_INVALID);
    EXPECT_EQ(scada_tag_map_status(owner_ctx(), nullptr), SCADA_E_INVALID);
    EXPECT_EQ(sizeof(scada_map_status), 32U);
}

// The region a refusal names, for every kind (review of PR 313): each
// kind of another process's region by its own value and index; the
// header, which is no region of another process, as none.
TEST(RefusedRegion, EveryKindHasItsValueAndIndex) {
    using scada::tag::RegionKind;
    constexpr std::uint16_t OWNER = 7;
    constexpr std::uint16_t QUEUE = 4095;
    struct Expected {
        RegionKind kind;
        std::uint8_t value;
        std::uint16_t index;
    };
    constexpr std::array<Expected, 8> TABLE{{
        {RegionKind::PROC, SCADA_REGION_PROC, OWNER},
        {RegionKind::TAGS, SCADA_REGION_TAGS, OWNER},
        {RegionKind::STRINGS, SCADA_REGION_STRINGS, OWNER},
        {RegionKind::CHANGES, SCADA_REGION_CHANGES, OWNER},
        {RegionKind::EVENTS, SCADA_REGION_QUEUE, QUEUE},
        {RegionKind::CMD, SCADA_REGION_QUEUE, QUEUE},
        {RegionKind::RESULT, SCADA_REGION_QUEUE, QUEUE},
        {RegionKind::HEADER, SCADA_REGION_NONE, 0},
    }};
    for (const Expected& expected : TABLE) {
        scada::tag::RegionIdentity identity;
        identity.kind = expected.kind;
        identity.owner_index = OWNER;
        identity.queue_id = QUEUE;
        const scada::tag::RefusedRegion got =
            scada::tag::refused_region(identity);
        EXPECT_EQ(got.kind, expected.value) << static_cast<int>(expected.kind);
        EXPECT_EQ(got.index, expected.index) << static_cast<int>(expected.kind);
    }
}

// A pre-fault that fails with `error` for its first `failures` calls, then
// succeeds; counts its calls in `calls`.
class FlakyPrefault {
public:
    FlakyPrefault(int failures, int error, int& calls) noexcept
        : failures_(failures), error_(error), calls_(&calls) {}
    int operator()() const noexcept {
        ++*calls_;
        return *calls_ <= failures_ ? error_ : 0;
    }

private:
    int failures_;
    int error_;
    int* calls_;
};

// Contract 3.3: a pre-fault interrupted by a signal is tried again and not
// counted; ENOMEM and EFAULT are refusals, EINVAL and the rest are not.
TEST(PrefaultRefusal, AnInterruptedPrefaultIsTriedAgain) {
    using scada::tag::PREFAULT_ATTEMPTS;
    using scada::tag::prefault_retrying;
    int calls = 0;
    EXPECT_EQ(
        prefault_retrying(FlakyPrefault(PREFAULT_ATTEMPTS - 1, EINTR, calls)),
        0);
    EXPECT_EQ(calls, PREFAULT_ATTEMPTS);
    calls = 0;
    const int error =
        prefault_retrying(FlakyPrefault(PREFAULT_ATTEMPTS, EINTR, calls));
    EXPECT_EQ(error, EINTR);
    EXPECT_EQ(calls, PREFAULT_ATTEMPTS);
    EXPECT_EQ(scada::tag::prefault_refusal(error), 0);
    calls = 0;
    EXPECT_EQ(prefault_retrying(FlakyPrefault(1, ENOMEM, calls)), ENOMEM);
    EXPECT_EQ(calls, 1);
}

TEST(PrefaultRefusal, OnlyEnomemAndEfaultAreRefusals) {
    using scada::tag::prefault_refusal;
    EXPECT_EQ(prefault_refusal(ENOMEM), ENOMEM);
    EXPECT_EQ(prefault_refusal(EFAULT), EFAULT);
    for (const int other : {0, EINVAL, EINTR, EAGAIN, EIO, EPERM}) {
        EXPECT_EQ(prefault_refusal(other), 0) << other;
    }
}

}  // namespace
