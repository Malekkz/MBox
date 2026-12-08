// scada_tag_map_status (contract 2.2, section 3.3; #117): a region of
// another process that cannot be mapped reads as missing, and the call
// shows why. The refusals are made real: an observer lowers its own limit
// of descriptors, or of locked memory under mlockall, after it has mapped
// the owner's `proc` region, so the owner reads as up while its tags cannot
// be mapped. The observer is a program of its own,
// `scada-tag-test-map-status-child`, run by fork and exec, so that its heap
// does not depend on the tests run before it (#321).

#include "scada/tag/scada_tag.h"

#include "attach_fixture.h"
#include "layout.h"
#include "map_status_child/map_status_seen.h"
#include "peer_regions.h"
#include "region_file.h"

#include <fcntl.h>
#include <gtest/gtest.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include <array>
#include <bit>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>

namespace {

using scada::tag::testing::AttachFixture;

// The owner `io`'s index in the tag set of the fixture.
constexpr std::uint16_t OWNER_IO = 0;

using scada::tag::testing::LIMIT_DESCRIPTORS;
using scada::tag::testing::LIMIT_LOCKED_MEMORY;
using scada::tag::testing::MapStatusSeen;
using Seen = MapStatusSeen;

// The exit status of a child whose exec failed, as a shell reports it.
constexpr int EXEC_FAILED = 127;

// Runs the observer program (`scada-tag-test-map-status-child`, a fresh
// process: #321) against the generation in `base`, lowering `limit`, and
// returns what it saw; `reported` is false if it did not report.
Seen in_child(const std::string& base, std::int64_t tagd_uid,
              std::string_view limit, bool& reported) {
    reported = false;
    Seen seen;
    std::array<int, 2> pipe{-1, -1};
    if (::pipe2(pipe.data(), O_CLOEXEC) != 0) {
        return seen;
    }
    // Built before the fork: the child only calls dup2, execv and _exit.
    std::string uid_text = std::to_string(tagd_uid);
    std::string limit_text(limit);
    std::string program = SCADA_TAG_MAP_STATUS_CHILD;
    std::string base_text = base;
    // The program, its three arguments and the null that ends them.
    constexpr std::size_t ARGS = 5;
    std::array<char*, ARGS> args{program.data(), base_text.data(),
                                 uid_text.data(), limit_text.data(), nullptr};
    const pid_t child = ::fork();
    if (child == 0) {
        if (::dup2(pipe[1], STDOUT_FILENO) == STDOUT_FILENO) {
            ::execv(args[0], args.data());
        }
        ::_exit(EXEC_FAILED);
    }
    ::close(pipe[1]);
    std::array<std::byte, sizeof(Seen)> bytes{};
    std::size_t got = 0;
    while (child > 0 && got < bytes.size()) {
        const ssize_t part = ::read(
            pipe[0], std::span(bytes).subspan(got).data(), bytes.size() - got);
        if (part <= 0) {
            break;
        }
        got += static_cast<std::size_t>(part);
    }
    ::close(pipe[0]);
    int status = 0;
    reported = child > 0 && ::waitpid(child, &status, 0) == child &&
               WIFEXITED(status) && WEXITSTATUS(status) == 0 &&
               got == bytes.size();
    return reported ? std::bit_cast<Seen>(bytes) : seen;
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
    const Seen seen = in_child(base().string(), std::int64_t{uid()},
                               LIMIT_DESCRIPTORS, reported);
    ASSERT_TRUE(reported);
    expect_refused(seen, EMFILE);
}

// The issue's case: a process under mlockall whose locked-memory limit has
// no room for another process's region. mmap refuses with EAGAIN.
TEST_F(MapStatus, ALockedMemoryLimitIsShownAsEagain) {
    ASSERT_NE(start_owner(), nullptr);
    bool reported = false;
    const Seen seen = in_child(base().string(), std::int64_t{uid()},
                               LIMIT_LOCKED_MEMORY, reported);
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
