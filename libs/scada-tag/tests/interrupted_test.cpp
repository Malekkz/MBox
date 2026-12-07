// The bounded retry after EINTR (decision D-249, #316): the helper itself,
// and the write of a retain or alive file through a fake file system. The
// allocation of a region file (posix_fallocate), the read of a retain file
// and the read of the boot_id call the operating system directly and have
// no seam; they use the same helper.

#include "interrupted.h"
#include "retain_file.h"

#include "scada/common/status.h"

#include <gtest/gtest.h>

#include <sys/types.h>

#include <array>
#include <cerrno>
#include <cstddef>
#include <memory>
#include <span>
#include <string>
#include <vector>

namespace {

using scada::StatusCode;
using scada::tag::INTERRUPTED_ATTEMPTS;
using scada::tag::retry_interrupted;

// A call that fails with `error` for its first `failures` calls, then
// succeeds; counts its calls in `calls`.
class FlakyCall {
public:
    FlakyCall(int failures, int error, int& calls) noexcept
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

TEST(Interrupted, AnInterruptedCallIsMadeAgain) {
    int calls = 0;
    EXPECT_EQ(
        retry_interrupted(FlakyCall(INTERRUPTED_ATTEMPTS - 1, EINTR, calls)),
        0);
    EXPECT_EQ(calls, INTERRUPTED_ATTEMPTS);
}

// The bound (review of PR 313): a storm of signals far longer than the
// bound ends the retries after INTERRUPTED_ATTEMPTS calls with EINTR. The
// unbounded loops it replaces would go on to the 100th call and succeed.
TEST(Interrupted, AStormOfSignalsEndsTheRetriesAtTheBound) {
    constexpr int STORM = 100;
    int calls = 0;
    EXPECT_EQ(retry_interrupted(FlakyCall(STORM, EINTR, calls)), EINTR);
    EXPECT_EQ(calls, INTERRUPTED_ATTEMPTS);
}

TEST(Interrupted, OnlyAnInterruptedCallIsMadeAgain) {
    for (const int error : {ENOSPC, EFBIG, EIO, EAGAIN}) {
        int calls = 0;
        EXPECT_EQ(retry_interrupted(FlakyCall(1, error, calls)), error);
        EXPECT_EQ(calls, 1) << error;
    }
}

// A file system whose writes are interrupted by a signal `interruptions`
// times in a row before they write everything; it records the writes, the
// rename and the unlinks.
class InterruptedWrites final : public scada::tag::RetainFileOps {
public:
    explicit InterruptedWrites(int interruptions) noexcept
        : interruptions_(interruptions) {}

    int create(int /*dir_fd*/, const std::string& /*name*/,
               std::unique_ptr<scada::tag::RetainWriteFile>& out) override {
        out = std::make_unique<File>(*this);
        return 0;
    }
    int rename(int /*dir_fd*/, const std::string& /*from*/,
               const std::string& /*target*/) noexcept override {
        renamed_ = true;
        return 0;
    }
    int sync_directory(int /*dir_fd*/) noexcept override { return 0; }
    int unlink(int /*dir_fd*/, const std::string& name) noexcept override {
        unlinked_.push_back(name);
        return 0;
    }

    [[nodiscard]] int writes() const noexcept { return writes_; }
    [[nodiscard]] bool renamed() const noexcept { return renamed_; }
    [[nodiscard]] const std::vector<std::string>& unlinked() const noexcept {
        return unlinked_;
    }

private:
    class File final : public scada::tag::RetainWriteFile {
    public:
        explicit File(InterruptedWrites& ops) noexcept : ops_(&ops) {}
        int set_mode(mode_t /*mode*/) noexcept override { return 0; }
        int write(std::span<const std::byte> bytes,
                  std::size_t& written) noexcept override {
            ++ops_->writes_;
            if (ops_->writes_ <= ops_->interruptions_) {
                return EINTR;
            }
            written = bytes.size();
            return 0;
        }
        int sync() noexcept override { return 0; }

    private:
        InterruptedWrites* ops_;
    };

    int interruptions_;
    int writes_ = 0;
    bool renamed_ = false;
    std::vector<std::string> unlinked_;
};

constexpr std::array<std::byte, 4> CONTENT{std::byte{1}, std::byte{2},
                                           std::byte{3}, std::byte{4}};
constexpr const char* NAME = "alive";
constexpr const char* TEMPORARY = ".tmp.alive.1";

TEST(InterruptedWrite, AWriteInterruptedLessThanTheBoundCompletes) {
    InterruptedWrites ops(INTERRUPTED_ATTEMPTS - 1);
    std::string detail;
    EXPECT_TRUE(scada::tag::write_file_atomically(-1, NAME, TEMPORARY, CONTENT,
                                                  detail, ops)
                    .ok())
        << detail;
    EXPECT_EQ(ops.writes(), INTERRUPTED_ATTEMPTS);
    EXPECT_TRUE(ops.renamed());
}

// Past the bound the write fails as any failed write does: IO_ERROR, the
// temporary file removed, the old file left (no rename).
TEST(InterruptedWrite, AStormOfSignalsFailsTheWriteAtTheBound) {
    constexpr int STORM = 100;
    InterruptedWrites ops(STORM);
    std::string detail;
    const scada::Status status = scada::tag::write_file_atomically(
        -1, std::string(NAME), std::string(TEMPORARY), CONTENT, detail, ops);
    EXPECT_EQ(status.code(), StatusCode::IO_ERROR);
    EXPECT_EQ(ops.writes(), INTERRUPTED_ATTEMPTS);
    EXPECT_FALSE(ops.renamed());
    ASSERT_FALSE(ops.unlinked().empty());
    // The first unlink is of a temporary left by an earlier life; the last
    // removes this one.
    EXPECT_EQ(ops.unlinked().back(), TEMPORARY);
    EXPECT_NE(detail.find(TEMPORARY), std::string::npos) << detail;
}

}  // namespace
