// sys.proc.tagd.foreign_layout_processes (configuration schemas 12.5;
// decisions D-300, D-304): the processes that hold the lock of their `proc`
// region in a generation whose header has another layout version, each
// generation and process once, as scada-tagd's latest complete look found
// them. A look that could not see a generation keeps what the one before
// found there, and does not write the tag.

#include "scada/tag/generation_host.h"
#include "scada/tag/scada_tag.h"
#include "scada/tag/tag_set.h"
#include "scada/tag/types.h"

#include "attach_fixture.h"
#include "layout.h"
#include "temp_database.h"

#include "scada/common/clock.h"
#include "scada/common/fd.h"

#include <gtest/gtest.h>

#include <sys/file.h>

#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <ios>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

using scada::Fd;
using scada::tag::CheckReport;
using scada::tag::OwnerDefinition;
using scada::tag::TagDefinition;
using scada::tag::TagSet;
using scada::tag::TagType;
using scada::tag::testing::open_file;
using scada::tag::testing::touch;

constexpr std::string_view FOREIGN_TAG =
    "sys.proc.tagd.foreign_layout_processes";
// Layout version 1, which this build is not.
constexpr std::uint32_t EARLIER = 1;
static_assert(EARLIER < scada::tag::LAYOUT_VERSION);
// Two generations a build of layout version 1 left.
constexpr std::uint64_t EIGHT = 8;
constexpr std::uint64_t NINE = 9;

class ForeignLayoutProcesses : public scada::tag::testing::AttachFixture {
protected:
    // The fixture's set with the owner `tagd` and the tag as stage 6 makes
    // them, without queues.
    [[nodiscard]] static TagSet with_tag() {
        TagSet set = tag_set();
        set.queues.clear();
        set.owners.push_back(OwnerDefinition{
            .name = "tagd",
            .process = "tagd",
            .change_ring_capacity = scada::tag::MIN_CHANGE_RING_CAPACITY});
        set.tags.push_back(TagDefinition{.name = std::string(FOREIGN_TAG),
                                         .owner = "tagd",
                                         .type = TagType::UINT64});
        return set;
    }

    void SetUp() override {
        AttachFixture::SetUp();
        base_dir_ = base().string();
        start_host(with_tag());
        const scada_attach_opts options{.base_dir = base_dir_.c_str(),
                                        .retain_dir = nullptr,
                                        .tagd_uid = std::int64_t{uid()}};
        ASSERT_EQ(scada_tag_attach_opts("web", &options, &web_), SCADA_OK);
        ASSERT_EQ(scada_tag_resolve(web_, FOREIGN_TAG.data(), &handle_),
                  SCADA_OK);
    }

    void TearDown() override {
        scada_tag_detach(web_);
        web_ = nullptr;
        drop_host();
        AttachFixture::TearDown();
    }

    // A directory as a build of layout version 1 leaves it: a header of 12
    // bytes, and the `proc` files of `processes`, whose locks the returned
    // descriptors hold.
    [[nodiscard]] std::vector<Fd> foreign_generation(
        std::uint64_t generation, const std::vector<std::string>& processes) {
        const std::filesystem::path dir = generation_dir(generation);
        std::filesystem::create_directory(dir);
        write_header(dir / "header", true);
        std::vector<Fd> locks;
        for (const std::string& process : processes) {
            const std::filesystem::path path = dir / ("proc." + process);
            touch(path);
            Fd lock = open_file(path);
            EXPECT_EQ(::flock(lock.get(), LOCK_EX | LOCK_NB), 0) << path;
            locks.push_back(std::move(lock));
        }
        return locks;
    }

    // A header of layout version 1, or only its magic, which no version
    // can be read from.
    static void write_header(const std::filesystem::path& path, bool whole) {
        const auto magic =
            std::bit_cast<std::array<char, 8>>(scada::tag::REGION_MAGIC);
        const auto layout = std::bit_cast<std::array<char, 4>>(EARLIER);
        std::ofstream header(path, std::ios::binary | std::ios::trunc);
        header.write(magic.data(), magic.size());
        if (whole) {
            header.write(layout.data(), layout.size());
        }
    }

    // A check; the report's count.
    std::size_t check() {
        const CheckReport report = host().check(scada::monotonic_ns());
        return report.foreign_attached.size();
    }

    // The tag as `web` reads it, with scada-tagd's heartbeat fresh.
    [[nodiscard]] scada_value read_tag() {
        host().heartbeat(scada::monotonic_ns());
        scada_value value{};
        EXPECT_EQ(scada_tag_read(web_, handle_, &value), SCADA_OK);
        return value;
    }

private:
    std::string base_dir_;
    scada_ctx* web_ = nullptr;
    std::uint32_t handle_ = SCADA_INVALID_HANDLE;
};

// T1: 0 at the first check; one per generation and process, so a process
// in two generations counts twice; a lock that cannot be tried counts;
// written only when the count changes.
TEST_F(ForeignLayoutProcesses, CountsEachGenerationAndProcessOnce) {
    EXPECT_EQ(check(), 0U);
    const scada_value first = read_tag();
    EXPECT_EQ(first.quality, SCADA_QUALITY_GOOD);
    EXPECT_EQ(first.value, 0U);
    EXPECT_EQ(check(), 0U);
    EXPECT_EQ(read_tag().update_mono_ns, first.update_mono_ns);

    std::vector<Fd> eight = foreign_generation(EIGHT, {"io"});
    EXPECT_EQ(check(), 1U);
    EXPECT_EQ(read_tag().value, 1U);
    std::vector<Fd> nine = foreign_generation(NINE, {"io"});
    EXPECT_EQ(check(), 2U);
    EXPECT_EQ(read_tag().value, 2U);
    std::filesystem::create_symlink("nowhere",
                                    generation_dir(NINE) / "proc.ghost");
    EXPECT_EQ(check(), 3U);
    const scada_value three = read_tag();
    EXPECT_EQ(three.value, 3U);
    EXPECT_EQ(check(), 3U);
    EXPECT_EQ(read_tag().update_mono_ns, three.update_mono_ns);

    // All released: 0.
    eight.clear();
    nine.clear();
    std::filesystem::remove(generation_dir(NINE) / "proc.ghost");
    EXPECT_EQ(check(), 0U);
    EXPECT_EQ(read_tag().value, 0U);
}

// A header that cannot be read for a moment does not lower the count: a
// generation once found of another layout version stays so (D-304).
TEST_F(ForeignLayoutProcesses, AnUnreadableHeaderKeepsTheCount) {
    const std::vector<Fd> locks = foreign_generation(NINE, {"io", "web"});
    EXPECT_EQ(check(), 2U);
    write_header(generation_dir(NINE) / "header", false);
    EXPECT_EQ(check(), 2U);
    EXPECT_EQ(read_tag().value, 2U);
    write_header(generation_dir(NINE) / "header", true);
    EXPECT_EQ(check(), 2U);
}

// A look that cannot see a generation keeps what the look before found in
// it, and the tag is written only after a complete look: here gen-8 cannot
// be opened (a symbolic link, never followed), while gen-9's lock goes. A
// write after that look would give 1; the tag stays 2 until gen-8 can be
// looked at again.
TEST_F(ForeignLayoutProcesses, AFailedLookNeverWritesTheTag) {
    const std::vector<Fd> eight = foreign_generation(EIGHT, {"io"});
    std::vector<Fd> nine = foreign_generation(NINE, {"io"});
    EXPECT_EQ(check(), 2U);
    EXPECT_EQ(read_tag().value, 2U);

    std::filesystem::rename(generation_dir(EIGHT), base() / "aside");
    std::filesystem::create_directory_symlink("aside", generation_dir(EIGHT));
    nine.clear();
    // gen-8 kept from the look before; gen-9 has none now.
    EXPECT_EQ(check(), 1U);
    EXPECT_EQ(read_tag().value, 2U);

    std::filesystem::remove(generation_dir(EIGHT));
    std::filesystem::rename(base() / "aside", generation_dir(EIGHT));
    EXPECT_EQ(check(), 1U);
    EXPECT_EQ(read_tag().value, 1U);
}

}  // namespace
