// sys.proc.tagd.regions_refused (configuration schemas 12.5, tag database
// 3.3; decision D-271): a `proc` region of another process that scada-tagd
// cannot map counts in the tag and in the check's report, and still counts
// as missing for the `down` flag. The refusal is made real: the limit of
// descriptors is lowered and every descriptor below it taken, so that
// `open` fails with EMFILE.

#include "scada/tag/generation_host.h"
#include "scada/tag/scada_tag.h"
#include "scada/tag/tag_set.h"
#include "scada/tag/types.h"

#include "attach_fixture.h"
#include "descriptors_used_up.h"
#include "retain_file.h"

#include "scada/common/clock.h"

#include <gtest/gtest.h>

#include <sys/stat.h>
#include <sys/types.h>

#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace {

using scada::tag::CheckReport;
using scada::tag::OwnerDefinition;
using scada::tag::RetainFileOps;
using scada::tag::RetainWriteFile;
using scada::tag::TagDefinition;
using scada::tag::TagSet;
using scada::tag::TagType;
using scada::tag::testing::DescriptorsUsedUp;

constexpr std::string_view REGIONS_REFUSED = "sys.proc.tagd.regions_refused";
// The retain directory's modes: made private, then as scada-tagd requires.
constexpr mode_t PRIVATE_MODE = 0700;
constexpr mode_t RETAIN_MODE = 02750;
// How long a test waits for the retain writer to close its files.
constexpr std::chrono::seconds WRITER_WAIT_LIMIT{10};

// The retain writer's file calls with a gate (#383). The writer is a thread
// of its own: a file it closes while the descriptors are used up frees one,
// and the check's open of a region then succeeds. While the gate is
// closed, the writer waits before it creates a file; `close_gate` returns
// once it has no file open, so that no descriptor can come free until the
// gate opens again.
class GatedFiles final : public RetainFileOps {
public:
    int create(int dir_fd, const std::string& name,
               std::unique_ptr<RetainWriteFile>& out) override {
        {
            std::unique_lock lock(mutex_);
            changed_.wait(lock, [this] { return !closed_; });
            ++open_;
        }
        std::unique_ptr<RetainWriteFile> file;
        const int error =
            scada::tag::system_retain_file_ops().create(dir_fd, name, file);
        if (error != 0) {
            closed_one();
            return error;
        }
        out = std::make_unique<Counted>(std::move(file), *this);
        return 0;
    }
    int rename(int dir_fd, const std::string& from,
               const std::string& target) noexcept override {
        return scada::tag::system_retain_file_ops().rename(dir_fd, from,
                                                           target);
    }
    int sync_directory(int dir_fd) noexcept override {
        return scada::tag::system_retain_file_ops().sync_directory(dir_fd);
    }
    int unlink(int dir_fd, const std::string& name) noexcept override {
        return scada::tag::system_retain_file_ops().unlink(dir_fd, name);
    }

    // Closes the gate and waits, at most `limit`, until the writer has no
    // file open. False if the limit was reached.
    [[nodiscard]] bool close_gate(std::chrono::milliseconds limit) {
        std::unique_lock lock(mutex_);
        closed_ = true;
        return changed_.wait_for(lock, limit, [this] { return open_ == 0; });
    }
    void open_gate() {
        {
            const std::lock_guard lock(mutex_);
            closed_ = false;
        }
        changed_.notify_all();
    }

private:
    // A file of the writer; destroying it closes it.
    class Counted final : public RetainWriteFile {
    public:
        Counted(std::unique_ptr<RetainWriteFile> file, GatedFiles& gate)
            : file_(std::move(file)), gate_(gate) {}
        ~Counted() override {
            file_.reset();
            gate_.closed_one();
        }
        Counted(const Counted&) = delete;
        Counted& operator=(const Counted&) = delete;
        Counted(Counted&&) = delete;
        Counted& operator=(Counted&&) = delete;

        int set_mode(mode_t mode) noexcept override {
            return file_->set_mode(mode);
        }
        int write(std::span<const std::byte> bytes,
                  std::size_t& written) noexcept override {
            return file_->write(bytes, written);
        }
        int sync() noexcept override { return file_->sync(); }

    private:
        std::unique_ptr<RetainWriteFile> file_;
        GatedFiles& gate_;
    };

    void closed_one() noexcept {
        {
            const std::lock_guard lock(mutex_);
            --open_;
        }
        changed_.notify_all();
    }

    std::mutex mutex_;
    std::condition_variable changed_;
    std::size_t open_ = 0;  // guarded by mutex_
    bool closed_ = false;   // guarded by mutex_
};

// Opens the gate when it goes, so that the writer never waits past a
// failed assertion.
class GateClosed {
public:
    explicit GateClosed(GatedFiles& gate) : gate_(gate) {}
    ~GateClosed() { gate_.open_gate(); }
    GateClosed(const GateClosed&) = delete;
    GateClosed& operator=(const GateClosed&) = delete;
    GateClosed(GateClosed&&) = delete;
    GateClosed& operator=(GateClosed&&) = delete;

private:
    GatedFiles& gate_;
};

class RegionsRefused : public scada::tag::testing::AttachFixture {
protected:
    // The fixture's set with the owner `tagd` and its tag as stage 6 makes
    // them; without queues unless `queues`, so that only `proc` regions are
    // looked at; with plant.level RETAIN if `retain`, so that the retain
    // keeper reads `io`'s `tags` region.
    [[nodiscard]] static TagSet with_regions_refused(bool queues = false,
                                                     bool retain = false) {
        TagSet set = tag_set();
        if (!queues) {
            set.queues.clear();
        }
        if (retain) {
            for (TagDefinition& tag : set.tags) {
                if (tag.name == "plant.level") {
                    tag.retain = true;
                }
            }
        }
        set.owners.push_back(OwnerDefinition{
            .name = "tagd",
            .process = "tagd",
            .change_ring_capacity = scada::tag::MIN_CHANGE_RING_CAPACITY});
        set.tags.push_back(TagDefinition{.name = std::string(REGIONS_REFUSED),
                                         .owner = "tagd",
                                         .type = TagType::UINT64});
        return set;
    }

    [[nodiscard]] scada_attach_opts opts() const {
        return {.base_dir = base_dir_.c_str(),
                .retain_dir = nullptr,
                .tagd_uid = std::int64_t{uid()}};
    }

    void SetUp() override {
        AttachFixture::SetUp();
        base_dir_ = base().string();
    }

    void TearDown() override {
        scada_tag_detach(io_);
        scada_tag_detach(web_);
        io_ = nullptr;
        web_ = nullptr;
        // Before `files_` goes: the host's retain writer uses it.
        drop_host();
        AttachFixture::TearDown();
    }

    // `io` attached, RUNNING and beating; `web` attached as the reader of
    // the tag.
    void attach_processes() {
        const scada_attach_opts options = opts();
        ASSERT_EQ(scada_tag_attach_opts("io", &options, &io_), SCADA_OK);
        ASSERT_EQ(scada_tag_heartbeat(io_), SCADA_OK);
        ASSERT_EQ(scada_tag_attach_opts("web", &options, &web_), SCADA_OK);
        ASSERT_EQ(scada_tag_resolve(web_, REGIONS_REFUSED.data(), &handle_),
                  SCADA_OK);
    }

    // The tag as `web` reads it, with scada-tagd's heartbeat fresh.
    [[nodiscard]] scada_value read_tag() {
        host().heartbeat(scada::monotonic_ns());
        scada_value value{};
        EXPECT_EQ(scada_tag_read(web_, handle_, &value), SCADA_OK);
        return value;
    }

    // `name` in generation 1 replaced by a copy of itself, a file of
    // another inode: a reader that had it mapped opens it again (TD 3.3).
    [[nodiscard]] bool replace_with_copy(std::string_view name) const {
        const std::filesystem::path path = base() / "gen-1" / name;
        const std::filesystem::path copy = path.string() + ".copy";
        std::error_code error;
        std::filesystem::copy_file(path, copy, error);
        if (!error) {
            std::filesystem::rename(copy, path, error);
        }
        return !error;
    }

    // Both processes beat now.
    [[nodiscard]] bool beat() const {
        return scada_tag_heartbeat(io_) == SCADA_OK &&
               scada_tag_heartbeat(web_) == SCADA_OK;
    }

    // The retain writer's file calls, for a host started with them.
    [[nodiscard]] GatedFiles& files() { return files_; }

private:
    GatedFiles files_;
    std::string base_dir_;
    scada_ctx* io_ = nullptr;
    scada_ctx* web_ = nullptr;
    std::uint32_t handle_ = SCADA_INVALID_HANDLE;
};

// The owner's ruling on "down" (D-271): a refused `proc` region is missing
// for the down flag, exactly as an absent one; the refusal only adds the
// count. `io` and `web` attached after the first check, so the check after
// it maps their regions for the first time and is refused.
TEST_F(RegionsRefused, ARefusedProcRegionIsDownAndCounted) {
    start_host(with_regions_refused());
    const CheckReport first = host().check(scada::monotonic_ns());
    EXPECT_EQ(first.regions_refused.now, 0U);
    EXPECT_FALSE(first.regions_refused.rose);
    attach_processes();
    // Written at the first check, GOOD, before any refusal.
    const scada_value before = read_tag();
    EXPECT_EQ(before.quality, SCADA_QUALITY_GOOD);
    EXPECT_EQ(before.value, 0U);
    ASSERT_EQ(host().is_down("io"), true);

    CheckReport refused;
    {
        const DescriptorsUsedUp used_up;
        ASSERT_TRUE(used_up.used_up());
        ASSERT_TRUE(beat());
        refused = host().check(scada::monotonic_ns());
    }
    // Down still, and no change: missing, as before the refusal.
    EXPECT_EQ(host().is_down("io"), true);
    EXPECT_EQ(host().is_down("web"), true);
    EXPECT_TRUE(refused.changes.empty());
    // Two regions, each once, though the host and the retain keeper may
    // each probe them.
    EXPECT_EQ(refused.regions_refused.now, 2U);
    EXPECT_TRUE(refused.regions_refused.rose);
    EXPECT_EQ(refused.regions_refused.example.kind, SCADA_REGION_PROC);
    EXPECT_EQ(refused.regions_refused.example.error, EMFILE);
    EXPECT_EQ(refused.regions_refused.example.generation, host().generation());
    // Named, for the operator: the first refused process by index, `io`.
    EXPECT_EQ(refused.regions_refused.example.name, "proc.io");
    EXPECT_EQ(refused.regions_refused.example.process, "io");
    EXPECT_EQ(read_tag().value, 2U);

    // With descriptors again the regions are mapped: up, nothing refused.
    ASSERT_TRUE(beat());
    const CheckReport mapped = host().check(scada::monotonic_ns());
    EXPECT_EQ(host().is_down("io"), false);
    EXPECT_EQ(host().is_down("web"), false);
    EXPECT_EQ(mapped.changes.size(), 2U);
    EXPECT_EQ(mapped.regions_refused.now, 0U);
    EXPECT_FALSE(mapped.regions_refused.rose);
    EXPECT_EQ(read_tag().value, 0U);
}

// A watched queue whose file is replaced and then refused counts as the
// one refused region, named; once removed it counts no more (the C++
// review of PR 355: a refusal of `follow_region` that is dropped, or not
// reset when the file goes, would show).
TEST_F(RegionsRefused, ARefusedQueueCountsUntilItIsRemoved) {
    start_host(with_regions_refused(/*queues=*/true));
    attach_processes();
    ASSERT_TRUE(beat());
    static_cast<void>(host().check(scada::monotonic_ns()));
    ASSERT_TRUE(std::filesystem::exists(base() / "gen-1" / "events.io"));
    ASSERT_TRUE(replace_with_copy("events.io"));

    CheckReport refused;
    {
        const DescriptorsUsedUp used_up;
        ASSERT_TRUE(used_up.used_up());
        refused = host().check(scada::monotonic_ns());
    }
    EXPECT_EQ(refused.regions_refused.now, 1U);
    EXPECT_EQ(refused.regions_refused.example.kind, SCADA_REGION_QUEUE);
    EXPECT_EQ(refused.regions_refused.example.name, "events.io");
    EXPECT_EQ(refused.regions_refused.example.process, "io");
    EXPECT_EQ(refused.regions_refused.example.error, EMFILE);
    EXPECT_EQ(read_tag().value, 1U);

    std::filesystem::remove(base() / "gen-1" / "events.io");
    const CheckReport removed = host().check(scada::monotonic_ns());
    EXPECT_EQ(removed.regions_refused.now, 0U);
    EXPECT_EQ(read_tag().value, 0U);
}

// The retain keeper's refused `tags` region counts and is named (the C++
// review of PR 355). With a retain directory the keeper looks at `tags.io`
// at every check (`read_current`); the `proc` regions are mapped by a first
// check, then `tags.io` is replaced by a copy, which the next look opens
// and is refused.
TEST_F(RegionsRefused, TheKeepersRefusedTagsRegionCounts) {
    const std::filesystem::path retain = root() / "retain";
    ASSERT_EQ(::mkdir(retain.c_str(), PRIVATE_MODE), 0);
    ASSERT_EQ(::chmod(retain.c_str(), RETAIN_MODE), 0);
    use_retain_dir(retain.string());
    start_host(with_regions_refused(/*queues=*/false, /*retain=*/true),
               &files());
    attach_processes();
    ASSERT_TRUE(beat());
    static_cast<void>(host().check(scada::monotonic_ns()));
    ASSERT_TRUE(replace_with_copy("tags.io"));

    CheckReport refused;
    {
        // The first check gave the writer files to write (#383): none may
        // close while the descriptors are used up. This holds only while
        // the retain writer is the one thread that can close a descriptor
        // in this window: a new thread of the host that opens or closes
        // files would need a gate of its own.
        const GateClosed gate(files());
        ASSERT_TRUE(files().close_gate(WRITER_WAIT_LIMIT));
        const DescriptorsUsedUp used_up;
        ASSERT_TRUE(used_up.used_up());
        refused = host().check(scada::monotonic_ns());
    }
    EXPECT_EQ(refused.regions_refused.now, 1U);
    EXPECT_EQ(refused.regions_refused.example.kind, SCADA_REGION_TAGS);
    EXPECT_EQ(refused.regions_refused.example.name, "tags.io");
    EXPECT_EQ(refused.regions_refused.example.process, "io");
    EXPECT_EQ(refused.regions_refused.example.error, EMFILE);
}

}  // namespace
