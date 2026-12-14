// Unit tests for the C interface (contract, section 13): arguments, return
// codes, errno and the status structure. What attach does to the regions is
// tested in attachment_test.cpp.

#include "scada/tag/scada_tag.h"
#include "scada/tag/tag_set.h"

#include "attach_fixture.h"
#include "layout.h"
#include "shared_memory.h"

#include "scada/common/clock.h"
#include "scada/common/mapped_region.h"
#include "scada/common/result.h"
#include "scada/tag/generation_host.h"
#include "scada/tag/types.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <iterator>
#include <string>
#include <string_view>
#include <vector>

namespace {

using scada::MappedRegion;
using scada::tag::GenerationState;
using scada::tag::testing::PROCESS_IO;
using scada::tag::testing::QUEUE_CMD;

// A generation left by the build before layout version 2, and one left by
// a newer build before a rollback (issue #228).
constexpr std::uint32_t EARLIER_LAYOUT_VERSION = 1;
constexpr std::uint32_t LATER_LAYOUT_VERSION = scada::tag::LAYOUT_VERSION + 1;
// The bit patterns of two FLOAT64 values, 42.5 and -7.25.
constexpr std::uint64_t LEVEL_BITS = 0x4045'4000'0000'0000U;
constexpr std::uint64_t OTHER_LEVEL_BITS = 0xC01D'0000'0000'0000U;
// A value beyond every uid.
constexpr std::int64_t NO_UID = 0x1'0000'0000;
// A wait that should end long before this has failed.
constexpr int WAIT_LIMIT_MS = 10'000;
constexpr std::int64_t NANOSECONDS_PER_MILLISECOND = 1'000'000;

// A context, detached when the test ends.
class Context {
public:
    Context() = default;
    ~Context() { scada_tag_detach(ctx_); }
    Context(const Context&) = delete;
    Context& operator=(const Context&) = delete;
    Context(Context&&) = delete;
    Context& operator=(Context&&) = delete;

    [[nodiscard]] scada_ctx** out() { return &ctx_; }
    [[nodiscard]] scada_ctx* get() const { return ctx_; }
    void detach() {
        scada_tag_detach(ctx_);
        ctx_ = nullptr;
    }

private:
    scada_ctx* ctx_ = nullptr;
};

class CApi : public scada::tag::testing::AttachFixture {
protected:
    void SetUp() override {
        AttachFixture::SetUp();
        base_dir_ = base().string();
    }

    [[nodiscard]] scada_attach_opts opts() const {
        return {.base_dir = base_dir_.c_str(),
                .retain_dir = nullptr,
                .tagd_uid = std::int64_t{uid()}};
    }

    [[nodiscard]] int attach(const char* process, Context& context) const {
        const scada_attach_opts options = opts();
        return scada_tag_attach_opts(process, &options, context.out());
    }

private:
    std::string base_dir_;
};

TEST_F(CApi, AttachHeartbeatStatusDetach) {
    start_host();
    Context feeder;
    ASSERT_EQ(attach("io", feeder), SCADA_OK);
    ASSERT_NE(feeder.get(), nullptr);
    EXPECT_EQ(scada_tag_heartbeat(feeder.get()), SCADA_OK);

    host().heartbeat(scada::monotonic_ns());
    scada_status status{};
    EXPECT_EQ(scada_tag_status(feeder.get(), &status), SCADA_OK);
    EXPECT_EQ(status.generation, 1U);
    EXPECT_EQ(status.generation_state, SCADA_GENERATION_RUNNING);
    EXPECT_EQ(status.process_index, PROCESS_IO);
    EXPECT_EQ(status.tagd_down, 0);
    EXPECT_EQ(status.regions_created, 6U);
    EXPECT_EQ(status.regions_reused, 0U);
    EXPECT_EQ(status.records_repaired, 0U);
    EXPECT_LE(status.clock_syscall, 1);
    // The fixture has one owner and four processes (contract 0.9: the two
    // counts took the place of `reserved1`).
    EXPECT_EQ(status.owner_count, 1U);
    EXPECT_EQ(status.process_count, 4U);

    static_cast<void>(host().check(scada::monotonic_ns()));
    EXPECT_EQ(host().is_down("io"), false);
    feeder.detach();
    static_cast<void>(host().check(scada::monotonic_ns()));
    EXPECT_EQ(host().is_down("io"), true);

    // The regions stayed: the next attach reuses them.
    ASSERT_EQ(attach("io", feeder), SCADA_OK);
    EXPECT_EQ(scada_tag_status(feeder.get(), &status), SCADA_OK);
    EXPECT_EQ(status.regions_reused, 6U);
}

// The generation's `config_hash`, as its header holds it, for a process
// and an observer alike (contract 2.1; the driver's load needs it, CS 13.5).
TEST_F(CApi, TheConfigHashIsTheHeaders) {
    start_host();
    std::string why;
    const scada::Result<scada::tag::ConfigHash> expected =
        scada::tag::config_hash(tag_set(), why);
    ASSERT_TRUE(expected.ok()) << why;
    EXPECT_EQ(SCADA_CONFIG_HASH_SIZE, expected.value().size());
    Context feeder;
    ASSERT_EQ(attach("io", feeder), SCADA_OK);
    std::array<std::uint8_t, SCADA_CONFIG_HASH_SIZE> hash{};
    EXPECT_EQ(scada_tag_config_hash(feeder.get(), hash.data()), SCADA_OK);
    EXPECT_EQ(hash, expected.value());
    Context observer;
    const scada_attach_opts options = opts();
    ASSERT_EQ(scada_tag_observe_opts(&options, observer.out()), SCADA_OK);
    hash = {};
    EXPECT_EQ(scada_tag_config_hash(observer.get(), hash.data()), SCADA_OK);
    EXPECT_EQ(hash, expected.value());
    EXPECT_EQ(scada_tag_config_hash(nullptr, hash.data()), SCADA_E_INVALID);
    EXPECT_EQ(scada_tag_config_hash(feeder.get(), nullptr), SCADA_E_INVALID);
}

// The owner index of `name`, found through scada_owner_info.
std::uint16_t owner_index(scada_ctx* ctx, std::string_view name) {
    for (std::uint16_t index = 0;; ++index) {
        scada_owner_info_t owner{};
        if (scada_owner_info(ctx, index, &owner) != SCADA_OK) {
            ADD_FAILURE() << "no owner " << name;
            return 0;
        }
        if (std::string_view(std::data(owner.name)) == name) {
            return index;
        }
    }
}

// What scada_region_info gives for `kind` and `index`, as "name by
// process@index", or the code it returned.
std::string region_of(scada_ctx* ctx, std::uint8_t kind, std::uint16_t index) {
    scada_region_info_t info{};
    const int code = scada_region_info(ctx, kind, index, &info);
    if (code != SCADA_OK) {
        return "code " + std::to_string(code);
    }
    EXPECT_EQ(info.kind, kind);
    EXPECT_EQ(info.index, index);
    EXPECT_TRUE(std::ranges::all_of(
        info.reserved, [](std::uint8_t byte) { return byte == 0; }));
    return std::string(std::data(info.name)) + " by " +
           std::data(info.process) + "@" + std::to_string(info.process_index);
}

// One question to scada_region_info and its answer.
struct RegionCase {
    std::uint8_t kind = SCADA_REGION_NONE;
    std::uint16_t index = 0;
    std::string expected;
};

// Adds to `set` a second owner of `web`, a writer thread, with no string
// tags.
void add_a_writer_thread(scada::tag::TagSet& set) {
    set.owners.push_back(
        {.name = "web.panel",
         .process = "web",
         .change_ring_capacity = scada::tag::MIN_CHANGE_RING_CAPACITY});
    set.tags.push_back({.name = "panel.lamp",
                        .owner = "web.panel",
                        .type = scada::tag::TagType::BOOL});
}

// The answers for the owners `plant` (`io`, with strings) and `panel`
// (`web.panel`, without), the three queues and two processes.
std::vector<RegionCase> named_regions(std::uint16_t plant,
                                      std::uint16_t panel) {
    using scada::tag::testing::PROCESS_GUEST;
    using scada::tag::testing::PROCESS_WEB;
    using scada::tag::testing::QUEUE_EVENTS;
    const std::string by_io = " by io@" + std::to_string(PROCESS_IO);
    const std::string by_web = " by web@" + std::to_string(PROCESS_WEB);
    constexpr std::uint16_t QUEUE_RESULT = 2;
    return {
        {SCADA_REGION_TAGS, plant, "tags.io" + by_io},
        {SCADA_REGION_STRINGS, plant, "strings.io" + by_io},
        {SCADA_REGION_CHANGES, plant, "changes.io" + by_io},
        {SCADA_REGION_TAGS, panel, "tags.web.panel" + by_web},
        {SCADA_REGION_CHANGES, panel, "changes.web.panel" + by_web},
        // A queue is written by its producer.
        {SCADA_REGION_QUEUE, QUEUE_CMD, "cmd.io.web" + by_web},
        {SCADA_REGION_QUEUE, QUEUE_EVENTS, "events.io" + by_io},
        {SCADA_REGION_QUEUE, QUEUE_RESULT, "result.io.web" + by_io},
        {SCADA_REGION_PROC, PROCESS_IO, "proc.io" + by_io},
        {SCADA_REGION_PROC, PROCESS_GUEST,
         "proc.guest by guest@" + std::to_string(PROCESS_GUEST)},
    };
}

// The questions about regions that do not exist.
std::vector<RegionCase> missing_regions(std::uint16_t panel) {
    const std::string invalid = "code " + std::to_string(SCADA_E_INVALID);
    constexpr std::uint16_t OWNERS = 2;
    constexpr std::uint16_t QUEUES = 3;
    constexpr std::uint16_t PROCESSES = 4;
    constexpr std::uint8_t NO_KIND = SCADA_REGION_PROC + 1;
    return {
        // An owner with no string slots has no `strings` region (section 3).
        {SCADA_REGION_STRINGS, panel, invalid},
        // An index beyond its table, by kind.
        {SCADA_REGION_TAGS, OWNERS, invalid},
        {SCADA_REGION_CHANGES, OWNERS, invalid},
        {SCADA_REGION_QUEUE, QUEUES, invalid},
        {SCADA_REGION_PROC, PROCESSES, invalid},
        {SCADA_REGION_PROC, UINT16_MAX, invalid},
        // No kind.
        {SCADA_REGION_NONE, 0, invalid},
        {NO_KIND, 0, invalid},
    };
}

// Each of `cases` answered by `ctx` as the case expects.
void expect_answers(scada_ctx* ctx, const std::vector<RegionCase>& cases) {
    for (const RegionCase& question : cases) {
        EXPECT_EQ(region_of(ctx, question.kind, question.index),
                  question.expected);
    }
}

// Every region by its kind and index (contract 2.7, #357; D-291): its file
// name and the process that writes it, for a process and an observer
// alike, and the same once the generation is RETIRING.
TEST_F(CApi, ARegionIsNamedWithTheProcessThatWritesIt) {
    scada::tag::TagSet set = tag_set();
    add_a_writer_thread(set);
    start_host(set);
    Context feeder;
    ASSERT_EQ(attach("io", feeder), SCADA_OK);
    Context observer;
    const scada_attach_opts options = opts();
    ASSERT_EQ(scada_tag_observe_opts(&options, observer.out()), SCADA_OK);
    const std::uint16_t plant = owner_index(feeder.get(), "io");
    const std::uint16_t panel = owner_index(feeder.get(), "web.panel");
    std::vector<RegionCase> cases = named_regions(plant, panel);
    std::ranges::copy(missing_regions(panel), std::back_inserter(cases));
    expect_answers(feeder.get(), cases);
    expect_answers(observer.get(), cases);
    // The header does not change while the generation lives.
    set_generation_state(GenerationState::RETIRING);
    expect_answers(feeder.get(), cases);
}

// NULL arguments, and `*out` zeroed whatever the outcome.
TEST_F(CApi, ARegionInfoWithANullArgumentIsInvalid) {
    start_host();
    Context feeder;
    ASSERT_EQ(attach("io", feeder), SCADA_OK);
    scada_region_info_t info{};
    info.kind = SCADA_REGION_PROC;
    EXPECT_EQ(scada_region_info(nullptr, SCADA_REGION_PROC, 0, &info),
              SCADA_E_INVALID);
    EXPECT_EQ(info.kind, SCADA_REGION_NONE);
    EXPECT_EQ(scada_region_info(feeder.get(), SCADA_REGION_PROC, 0, nullptr),
              SCADA_E_INVALID);
}

TEST_F(CApi, TheRegionInfoStructureHasItsDocumentedLayout) {
    EXPECT_EQ(sizeof(scada_region_info_t), 96U);
    EXPECT_EQ(offsetof(scada_region_info_t, process), 48U);
    EXPECT_EQ(offsetof(scada_region_info_t, process_index), 80U);
    EXPECT_EQ(offsetof(scada_region_info_t, index), 82U);
    EXPECT_EQ(offsetof(scada_region_info_t, kind), 84U);
    EXPECT_EQ(SCADA_REGION_NAME_SIZE, 48);
}

TEST_F(CApi, TheStatusStructureHasItsDocumentedSize) {
    EXPECT_EQ(sizeof(scada_status), 32U);
    EXPECT_EQ(sizeof(scada_queue_stats_t), 80U);
    EXPECT_EQ(sizeof(scada_event_record), 256U);
    EXPECT_EQ(sizeof(scada_write_request), 64U);
    EXPECT_EQ(sizeof(scada_write_result), 32U);
    EXPECT_EQ(SCADA_E_BUSY, 14);
    EXPECT_EQ(SCADA_E_IO, 13);
    EXPECT_EQ(SCADA_E_PERMISSION, 12);
}

TEST_F(CApi, NullArgumentsAreInvalid) {
    start_host();
    Context feeder;
    const scada_attach_opts options = opts();
    EXPECT_EQ(scada_tag_attach_opts("io", &options, nullptr), SCADA_E_INVALID);
    EXPECT_EQ(scada_tag_attach_opts(nullptr, &options, feeder.out()),
              SCADA_E_INVALID);
    EXPECT_EQ(scada_tag_attach(nullptr, nullptr), SCADA_E_INVALID);
    EXPECT_EQ(scada_tag_heartbeat(nullptr), SCADA_E_INVALID);
    scada_status status{};
    EXPECT_EQ(scada_tag_status(nullptr, &status), SCADA_E_INVALID);
    ASSERT_EQ(attach("io", feeder), SCADA_OK);
    EXPECT_EQ(scada_tag_status(feeder.get(), nullptr), SCADA_E_INVALID);
    scada_tag_detach(nullptr);  // does nothing
}

TEST_F(CApi, AFailedAttachLeavesNoContext) {
    start_host();
    Context feeder;
    ASSERT_EQ(attach("io", feeder), SCADA_OK);
    // A pointer that holds something before the call holds nothing after.
    scada_ctx* context = feeder.get();
    const scada_attach_opts options = opts();
    EXPECT_EQ(scada_tag_attach_opts("stranger", &options, &context),
              SCADA_E_NOT_FOUND);
    EXPECT_EQ(context, nullptr);
}

TEST_F(CApi, WhoMayNotAttachAndWhy) {
    start_host();
    Context none;
    // Not in the process table; the wrong user; no process name.
    EXPECT_EQ(attach("stranger", none), SCADA_E_NOT_FOUND);
    EXPECT_EQ(attach("guest", none), SCADA_E_PERMISSION);
    EXPECT_EQ(attach("No Name", none), SCADA_E_INVALID);
    EXPECT_EQ(none.get(), nullptr);

    Context feeder;
    ASSERT_EQ(attach("io", feeder), SCADA_OK);
    Context second;
    EXPECT_EQ(attach("io", second), SCADA_E_BUSY);
    EXPECT_EQ(second.get(), nullptr);
}

TEST_F(CApi, TheUidOfTagdIsCheckedOrLookedUp) {
    start_host();
    Context none;
    scada_attach_opts options = opts();
    options.tagd_uid = std::int64_t{other_uid()};
    EXPECT_EQ(scada_tag_attach_opts("io", &options, none.out()),
              SCADA_E_PERMISSION);
    options.tagd_uid = -2;
    EXPECT_EQ(scada_tag_attach_opts("io", &options, none.out()),
              SCADA_E_INVALID);
    options.tagd_uid = NO_UID;
    EXPECT_EQ(scada_tag_attach_opts("io", &options, none.out()),
              SCADA_E_INVALID);
    // -1: the user scada-tagd. Either there is none on this machine, or it
    // is not the user of the test that owns the base directory.
    options.tagd_uid = -1;
    EXPECT_EQ(scada_tag_attach_opts("io", &options, none.out()),
              SCADA_E_PERMISSION);
}

TEST_F(CApi, WithoutOptionsTheDefaultDatabaseIsUsed) {
    // /dev/shm/scada of this machine, if any, is not the database of the
    // test and does not list the process.
    Context none;
    EXPECT_NE(scada_tag_attach("no-such-process-of-the-test", none.out()),
              SCADA_OK);
    EXPECT_EQ(none.get(), nullptr);
}

TEST_F(CApi, OperatingSystemErrorsComeWithErrno) {
    Context none;
    // No generation yet.
    errno = 0;
    EXPECT_EQ(attach("io", none), SCADA_E_IO);
    EXPECT_EQ(errno, ENOENT);

    const std::string nowhere = (root() / "nowhere").string();
    scada_attach_opts options = opts();
    options.base_dir = nowhere.c_str();
    errno = 0;
    EXPECT_EQ(scada_tag_attach_opts("io", &options, none.out()), SCADA_E_IO);
    EXPECT_EQ(errno, ENOENT);
}

TEST_F(CApi, Conformance12AnotherLayoutVersionRefusesToAttach) {
    start_host();
    for (const std::uint32_t version :
         {EARLIER_LAYOUT_VERSION, LATER_LAYOUT_VERSION}) {
        {
            const MappedRegion header = map_file("header");
            scada::tag::shared_at<scada::tag::RegionHeader>(header.bytes(), 0)
                .layout_version = version;
        }
        Context none;
        EXPECT_EQ(attach("io", none), SCADA_E_LAYOUT) << version;
        EXPECT_EQ(none.get(), nullptr);
    }
}

TEST_F(CApi, ARetiringGenerationIsReportedEverywhere) {
    start_host();
    Context feeder;
    ASSERT_EQ(attach("io", feeder), SCADA_OK);
    set_generation_state(GenerationState::RETIRING);
    EXPECT_EQ(scada_tag_heartbeat(feeder.get()), SCADA_E_RETIRING);
    scada_status status{};
    EXPECT_EQ(scada_tag_status(feeder.get(), &status), SCADA_E_RETIRING);
    EXPECT_EQ(status.generation_state, SCADA_GENERATION_RETIRING);
    EXPECT_EQ(status.generation, 1U);
    Context web;
    EXPECT_EQ(attach("web", web), SCADA_E_RETIRING);
}

TEST_F(CApi, TagdDownIsReportedAndTheContextKeepsWorking) {
    start_host();
    Context feeder;
    ASSERT_EQ(attach("io", feeder), SCADA_OK);
    host().stop();
    scada_status status{};
    EXPECT_EQ(scada_tag_status(feeder.get(), &status), SCADA_E_TAGD_DOWN);
    EXPECT_EQ(status.tagd_down, 1);
    EXPECT_EQ(status.generation_state, SCADA_GENERATION_RUNNING);
    EXPECT_EQ(scada_tag_heartbeat(feeder.get()), SCADA_OK);
}

TEST_F(CApi, TheTagStructuresHaveTheirDocumentedSizes) {
    EXPECT_EQ(sizeof(scada_value), 48U);
    EXPECT_EQ(sizeof(scada_tag_info_t), 168U);
    EXPECT_EQ(SCADA_INVALID_HANDLE, 0xFFFF'FFFFU);
    EXPECT_EQ(SCADA_E_NOT_OWNER, 4);
    EXPECT_EQ(SCADA_E_TYPE, 5);
    EXPECT_EQ(SCADA_FLAG_OWNER_DOWN, 1 << 5);
    EXPECT_EQ(SCADA_FLAG_LOCAL_TIME, 1 << 11);
}

TEST_F(CApi, ATagIsResolvedWrittenAndReadThroughTheCInterface) {
    start_host();
    Context feeder;
    Context web;
    ASSERT_EQ(attach("io", feeder), SCADA_OK);
    ASSERT_EQ(attach("web", web), SCADA_OK);

    std::uint32_t own = 0;
    std::uint32_t level = 0;
    ASSERT_EQ(scada_tag_resolve(feeder.get(), "plant.level", &own), SCADA_OK);
    ASSERT_EQ(scada_tag_resolve(web.get(), "plant.level", &level), SCADA_OK);
    EXPECT_EQ(own, level);

    scada_tag_info_t info{};
    ASSERT_EQ(scada_tag_info(web.get(), level, &info), SCADA_OK);
    EXPECT_EQ(std::string_view(std::data(info.name)), "plant.level");
    EXPECT_EQ(info.type, SCADA_TYPE_FLOAT64);

    scada_value written{};
    written.type = SCADA_TYPE_FLOAT64;
    written.quality = SCADA_QUALITY_GOOD;
    written.value = LEVEL_BITS;
    ASSERT_EQ(scada_tag_write(feeder.get(), own, &written), SCADA_OK);
    EXPECT_EQ(scada_tag_write(web.get(), level, &written), SCADA_E_NOT_OWNER);

    scada_value value{};
    ASSERT_EQ(scada_tag_read(web.get(), level, &value), SCADA_OK);
    EXPECT_EQ(value.value, LEVEL_BITS);
    EXPECT_EQ(value.quality, SCADA_QUALITY_GOOD);
    EXPECT_EQ(value.quality_flags, SCADA_FLAG_LOCAL_TIME);

    written.value = OTHER_LEVEL_BITS;
    ASSERT_EQ(scada_tag_write_many(feeder.get(), &own, 1, &written), SCADA_OK);
    int status = -1;
    ASSERT_EQ(scada_tag_read_many(web.get(), &level, 1, &value, &status),
              SCADA_OK);
    EXPECT_EQ(status, SCADA_OK);
    EXPECT_EQ(value.value, OTHER_LEVEL_BITS);
    ASSERT_EQ(scada_tag_read_many(web.get(), &level, 1, &value, nullptr),
              SCADA_OK);

    std::uint32_t note = 0;
    ASSERT_EQ(scada_tag_resolve(feeder.get(), "plant.note", &note), SCADA_OK);
    const std::string_view text = "valve 3 open";
    ASSERT_EQ(scada_tag_write_string(feeder.get(), note, text.data(),
                                     text.size(), SCADA_QUALITY_GOOD, 0, 0),
              SCADA_OK);
    ASSERT_EQ(scada_tag_resolve(web.get(), "plant.note", &note), SCADA_OK);
    std::array<char, SCADA_STRING_MAX> buffer{};
    std::size_t length = 0;
    scada_value meta{};
    ASSERT_EQ(scada_tag_read_string(web.get(), note, buffer.data(),
                                    buffer.size(), &length, &meta),
              SCADA_OK);
    EXPECT_EQ(std::string_view(buffer.data(), length), text);
    EXPECT_EQ(meta.type, SCADA_TYPE_STRING);
    // NULL with capacity 0 asks for the length alone (issue #42, point 5).
    std::size_t length_only = 0;
    scada_value meta_only{};
    ASSERT_EQ(scada_tag_read_string(web.get(), note, nullptr, 0, &length_only,
                                    &meta_only),
              SCADA_OK);
    EXPECT_EQ(length_only, text.size());
    EXPECT_EQ(meta_only.quality, SCADA_QUALITY_GOOD);
    EXPECT_EQ(meta_only.update_mono_ns, meta.update_mono_ns);
    // A buffer that is not NULL with capacity 0 is still too small.
    EXPECT_EQ(scada_tag_read_string(web.get(), note, buffer.data(), 0,
                                    &length_only, nullptr),
              SCADA_E_INVALID);
    EXPECT_EQ(length_only, text.size());
    // An empty text needs no pointer.
    EXPECT_EQ(scada_tag_write_string(feeder.get(), note, nullptr, 0,
                                     SCADA_QUALITY_GOOD, 0, 0),
              SCADA_OK);

    // The owner detaches: its tags read as down at once.
    feeder.detach();
    ASSERT_EQ(scada_tag_read(web.get(), level, &value), SCADA_OK);
    EXPECT_EQ(value.quality, SCADA_QUALITY_BAD);
    EXPECT_NE(value.quality_flags & SCADA_FLAG_OWNER_DOWN, 0);
}

TEST_F(CApi, NullArgumentsOfTheTagFunctionsAreInvalid) {
    start_host();
    Context feeder;
    ASSERT_EQ(attach("io", feeder), SCADA_OK);
    scada_ctx* const ctx = feeder.get();
    std::uint32_t handle = 0;
    ASSERT_EQ(scada_tag_resolve(ctx, "plant.level", &handle), SCADA_OK);
    scada_value value{};
    value.type = SCADA_TYPE_FLOAT64;
    scada_tag_info_t info{};
    std::array<char, SCADA_STRING_MAX> buffer{};
    std::size_t length = 0;

    std::uint32_t none = 0;
    EXPECT_EQ(scada_tag_resolve(nullptr, "plant.level", &none),
              SCADA_E_INVALID);
    EXPECT_EQ(none, SCADA_INVALID_HANDLE);
    EXPECT_EQ(scada_tag_resolve(ctx, nullptr, &none), SCADA_E_INVALID);
    EXPECT_EQ(scada_tag_resolve(ctx, "plant.level", nullptr), SCADA_E_INVALID);
    EXPECT_EQ(scada_tag_resolve(ctx, "plant.none", &none), SCADA_E_NOT_FOUND);
    EXPECT_EQ(none, SCADA_INVALID_HANDLE);

    EXPECT_EQ(scada_tag_info(nullptr, handle, &info), SCADA_E_INVALID);
    EXPECT_EQ(scada_tag_info(ctx, handle, nullptr), SCADA_E_INVALID);
    EXPECT_EQ(scada_tag_read(nullptr, handle, &value), SCADA_E_INVALID);
    EXPECT_EQ(scada_tag_read(ctx, handle, nullptr), SCADA_E_INVALID);
    EXPECT_EQ(scada_tag_write(nullptr, handle, &value), SCADA_E_INVALID);
    EXPECT_EQ(scada_tag_write(ctx, handle, nullptr), SCADA_E_INVALID);

    EXPECT_EQ(scada_tag_read_many(nullptr, &handle, 1, &value, nullptr),
              SCADA_E_INVALID);
    EXPECT_EQ(scada_tag_read_many(ctx, nullptr, 1, &value, nullptr),
              SCADA_E_INVALID);
    EXPECT_EQ(scada_tag_read_many(ctx, &handle, 1, nullptr, nullptr),
              SCADA_E_INVALID);
    EXPECT_EQ(scada_tag_read_many(ctx, nullptr, 0, nullptr, nullptr), SCADA_OK);
    EXPECT_EQ(scada_tag_write_many(nullptr, &handle, 1, &value),
              SCADA_E_INVALID);
    EXPECT_EQ(scada_tag_write_many(ctx, nullptr, 1, &value), SCADA_E_INVALID);
    EXPECT_EQ(scada_tag_write_many(ctx, &handle, 1, nullptr), SCADA_E_INVALID);
    EXPECT_EQ(scada_tag_write_many(ctx, nullptr, 0, nullptr), SCADA_OK);

    std::uint32_t note = 0;
    ASSERT_EQ(scada_tag_resolve(ctx, "plant.note", &note), SCADA_OK);
    EXPECT_EQ(scada_tag_read_string(nullptr, note, buffer.data(), buffer.size(),
                                    &length, nullptr),
              SCADA_E_INVALID);
    EXPECT_EQ(scada_tag_read_string(ctx, note, nullptr, buffer.size(), &length,
                                    nullptr),
              SCADA_E_INVALID);
    EXPECT_EQ(scada_tag_read_string(ctx, note, buffer.data(), buffer.size(),
                                    nullptr, nullptr),
              SCADA_E_INVALID);
    EXPECT_EQ(scada_tag_write_string(nullptr, note, "x", 1, 0, 0, 0),
              SCADA_E_INVALID);
    EXPECT_EQ(scada_tag_write_string(ctx, note, nullptr, 1, 0, 0, 0),
              SCADA_E_INVALID);
    EXPECT_EQ(scada_tag_write_string(ctx, note, buffer.data(),
                                     SCADA_STRING_MAX + 1, 0, 0, 0),
              SCADA_E_INVALID);
}

// D-29, issue #112: SCADA_E_NOT_OWNER comes before any check of the value,
// the length of the text included.
TEST_F(CApi, WriteStringOfAnotherOwnersTagIsNotOwnerWhateverTheText) {
    start_host();
    Context feeder;
    Context web;
    ASSERT_EQ(attach("io", feeder), SCADA_OK);
    ASSERT_EQ(attach("web", web), SCADA_OK);
    std::uint32_t note = 0;
    ASSERT_EQ(scada_tag_resolve(web.get(), "plant.note", &note), SCADA_OK);

    const std::string too_long(SCADA_STRING_MAX + 1, 'x');
    EXPECT_EQ(scada_tag_write_string(web.get(), note, too_long.data(),
                                     too_long.size(), SCADA_QUALITY_GOOD, 0, 0),
              SCADA_E_NOT_OWNER);
    const std::string not_utf8(1, '\xFF');
    EXPECT_EQ(scada_tag_write_string(web.get(), note, not_utf8.data(),
                                     not_utf8.size(), SCADA_QUALITY_GOOD, 0, 0),
              SCADA_E_NOT_OWNER);
    // The owner still gets SCADA_E_INVALID for the same text.
    std::uint32_t own = 0;
    ASSERT_EQ(scada_tag_resolve(feeder.get(), "plant.note", &own), SCADA_OK);
    EXPECT_EQ(scada_tag_write_string(feeder.get(), own, too_long.data(),
                                     too_long.size(), SCADA_QUALITY_GOOD, 0, 0),
              SCADA_E_INVALID);
}

TEST_F(CApi, TheChangeStructuresHaveTheirDocumentedSizes) {
    EXPECT_EQ(sizeof(scada_change), 32U);
    EXPECT_EQ(sizeof(scada_sub_stats_t), 48U);
    EXPECT_EQ(SCADA_WAIT_SLICE_MS, 100);
    EXPECT_EQ(offsetof(scada_sub_stats_t, last_gap), 45U);
    EXPECT_EQ(SCADA_GAP_NONE, 0);
    EXPECT_EQ(SCADA_GAP_OWNER_BACK, 5);
}

// A change written through the C interface arrives through it, and the
// wait set and notify work there too.
TEST_F(CApi, AChangeIsWrittenAndReceivedThroughTheCInterface) {
    start_host();
    Context feeder;
    Context web;
    ASSERT_EQ(attach("io", feeder), SCADA_OK);
    ASSERT_EQ(attach("web", web), SCADA_OK);
    scada_sub* sub = nullptr;
    ASSERT_EQ(scada_sub_open(web.get(), "io", &sub), SCADA_OK);
    scada_waitset* set = nullptr;
    ASSERT_EQ(scada_waitset_create(web.get(), &set), SCADA_OK);
    ASSERT_EQ(scada_waitset_add_sub(set, sub), SCADA_OK);
    ASSERT_EQ(scada_waitset_add_cycle(set, PROCESS_IO), SCADA_OK);

    std::uint32_t handle = 0;
    ASSERT_EQ(scada_tag_resolve(feeder.get(), "plant.level", &handle),
              SCADA_OK);
    scada_value value{};
    value.type = SCADA_TYPE_FLOAT64;
    value.value = LEVEL_BITS;
    ASSERT_EQ(scada_tag_write(feeder.get(), handle, &value), SCADA_OK);
    ASSERT_EQ(scada_tag_notify(feeder.get()), SCADA_OK);
    EXPECT_EQ(scada_waitset_wait(set, 0), SCADA_OK);
    scada_change change{};
    ASSERT_EQ(scada_sub_next(sub, &change, 0), SCADA_OK);
    EXPECT_EQ(change.handle, handle);
    EXPECT_EQ(change.value, LEVEL_BITS);
    EXPECT_EQ(scada_sub_next(sub, &change, 0), SCADA_E_TIMEOUT);
    scada_sub_stats_t stats{};
    ASSERT_EQ(scada_sub_stats(sub, &stats), SCADA_OK);
    EXPECT_EQ(stats.received, 1U);
    EXPECT_EQ(stats.owner_index, scada::tag::testing::OWNER_IO);
    EXPECT_EQ(stats.process_index, PROCESS_IO);
    int descriptor = -1;
    ASSERT_EQ(scada_waitset_fd(set, &descriptor), SCADA_OK);
    EXPECT_GE(descriptor, 0);
    scada_waitset_destroy(set);
    scada_sub_close(sub);
}

TEST_F(CApi, NullArgumentsOfTheChangeFunctionsAreInvalid) {
    start_host();
    Context web;
    ASSERT_EQ(attach("web", web), SCADA_OK);
    scada_ctx* const ctx = web.get();
    EXPECT_EQ(scada_tag_notify(nullptr), SCADA_E_INVALID);

    scada_sub* sub = nullptr;
    EXPECT_EQ(scada_sub_open(nullptr, "io", &sub), SCADA_E_INVALID);
    EXPECT_EQ(scada_sub_open(ctx, nullptr, &sub), SCADA_E_INVALID);
    EXPECT_EQ(scada_sub_open(ctx, "io", nullptr), SCADA_E_INVALID);
    EXPECT_EQ(scada_sub_open(ctx, "nobody", &sub), SCADA_E_NOT_FOUND);
    EXPECT_EQ(sub, nullptr);
    ASSERT_EQ(scada_sub_open(ctx, "io", &sub), SCADA_OK);
    scada_change change{};
    scada_sub_stats_t stats{};
    EXPECT_EQ(scada_sub_next(nullptr, &change, 0), SCADA_E_INVALID);
    EXPECT_EQ(scada_sub_next(sub, nullptr, 0), SCADA_E_INVALID);
    EXPECT_EQ(scada_sub_next(sub, &change, -1), SCADA_E_INVALID);
    EXPECT_EQ(scada_sub_stats(nullptr, &stats), SCADA_E_INVALID);
    EXPECT_EQ(scada_sub_stats(sub, nullptr), SCADA_E_INVALID);

    scada_waitset* set = nullptr;
    int descriptor = -1;
    EXPECT_EQ(scada_waitset_create(nullptr, &set), SCADA_E_INVALID);
    EXPECT_EQ(set, nullptr);
    EXPECT_EQ(scada_waitset_create(ctx, nullptr), SCADA_E_INVALID);
    ASSERT_EQ(scada_waitset_create(ctx, &set), SCADA_OK);
    EXPECT_EQ(scada_waitset_add_sub(nullptr, sub), SCADA_E_INVALID);
    EXPECT_EQ(scada_waitset_add_sub(set, nullptr), SCADA_E_INVALID);
    EXPECT_EQ(scada_waitset_add_cycle(nullptr, 0), SCADA_E_INVALID);
    EXPECT_EQ(scada_waitset_wait(nullptr, 0), SCADA_E_INVALID);
    EXPECT_EQ(scada_waitset_wait(set, -1), SCADA_E_INVALID);
    EXPECT_EQ(scada_waitset_fd(nullptr, &descriptor), SCADA_E_INVALID);
    EXPECT_EQ(scada_waitset_fd(set, nullptr), SCADA_E_INVALID);

    // Closing and destroying NULL does nothing.
    scada_sub_close(nullptr);
    scada_waitset_destroy(nullptr);
    scada_waitset_destroy(set);
    scada_sub_close(sub);
}

TEST_F(CApi, AnEventIsPostedAndTakenThroughTheCInterface) {
    start_host();
    Context web;
    Context feeder;
    // The consumer first, so that the producer finds its region at once.
    ASSERT_EQ(attach("web", web), SCADA_OK);
    ASSERT_EQ(attach("io", feeder), SCADA_OK);
    scada_queue* out = nullptr;
    scada_queue* reader = nullptr;
    ASSERT_EQ(scada_queue_open(feeder.get(), "events.io", &out), SCADA_OK);
    ASSERT_EQ(scada_queue_open(web.get(), "events.io", &reader), SCADA_OK);

    scada_event_record record{};
    record.kind = SCADA_EVENT_ALARM;
    record.payload_len = 1;
    record.payload[0] = 1;
    record.source_handle = SCADA_INVALID_HANDLE;
    ASSERT_EQ(scada_queue_post(out, &record, sizeof(record)), SCADA_OK);
    ASSERT_EQ(scada_tag_notify(feeder.get()), SCADA_OK);
    scada_event_record got{};
    // The queue region of `io` did not exist when `web` attached: the wait
    // looks for it again (at most once a second).
    ASSERT_EQ(scada_queue_next(reader, &got, sizeof(got), WAIT_LIMIT_MS),
              SCADA_OK);
    EXPECT_EQ(got.seq, 0U);
    EXPECT_EQ(got.kind, SCADA_EVENT_ALARM);
    EXPECT_EQ(scada_queue_ack(reader), SCADA_OK);

    scada_waitset* set = nullptr;
    ASSERT_EQ(scada_waitset_create(web.get(), &set), SCADA_OK);
    ASSERT_EQ(scada_waitset_add_queue(set, reader), SCADA_OK);
    EXPECT_EQ(scada_waitset_wait(set, 0), SCADA_E_TIMEOUT);
    ASSERT_EQ(scada_queue_post(out, &record, sizeof(record)), SCADA_OK);
    EXPECT_EQ(scada_waitset_wait(set, 0), SCADA_OK);
    ASSERT_EQ(scada_queue_next(reader, &got, sizeof(got), 0), SCADA_OK);
    EXPECT_EQ(got.seq, 1U);
    scada_waitset_destroy(set);
    scada_queue_close(reader);
    scada_queue_close(out);
}

TEST_F(CApi, ARequestIsPostedThroughTheCInterface) {
    start_host();
    Context web;
    Context driver;
    ASSERT_EQ(attach("io", driver), SCADA_OK);
    ASSERT_EQ(attach("web", web), SCADA_OK);
    scada_queue* out = nullptr;
    scada_queue* reader = nullptr;
    ASSERT_EQ(scada_queue_open(web.get(), "cmd.io.web", &out), SCADA_OK);
    ASSERT_EQ(scada_queue_open(driver.get(), "cmd.io.web", &reader), SCADA_OK);
    scada_write_request request{};
    request.target_handle = 1;
    request.operation = SCADA_OP_READ_NOW;
    request.source = SCADA_SOURCE_AUTO;
    request.expiry_mono_ns =
        scada::monotonic_ns() + (std::int64_t{SCADA_REQUEST_LIFETIME_MAX_MS} *
                                 NANOSECONDS_PER_MILLISECOND);
    ASSERT_EQ(scada_queue_post(out, &request, sizeof(request)), SCADA_OK);
    scada_write_request got{};
    ASSERT_EQ(scada_queue_next(reader, &got, sizeof(got), WAIT_LIMIT_MS),
              SCADA_OK);
    // Layout version 2: the queue id is counted from 1 in the id (D-200).
    EXPECT_EQ(got.request_id, (std::uint64_t{QUEUE_CMD} + 1U) << 48U);
    EXPECT_EQ(got.operation, SCADA_OP_READ_NOW);
    EXPECT_EQ(scada_queue_ack(reader), SCADA_E_INVALID);
    scada_queue_close(reader);
    scada_queue_close(out);
}

// An operator's request `operation` for tag handle 1 of `cmd.io.web`, with
// the value BOOL 1 unless it is a CANCEL, which carries none.
scada_write_request operator_command(std::uint8_t operation) {
    constexpr std::uint32_t OPERATOR_ID = 7;
    scada_write_request request{};
    request.target_handle = 1;
    request.operation = operation;
    request.source = SCADA_SOURCE_OPERATOR;
    request.user_id = OPERATOR_ID;
    if (operation != SCADA_OP_CANCEL) {
        request.value_type = SCADA_TYPE_BOOL;
        request.value = 1;
    }
    request.expiry_mono_ns =
        scada::monotonic_ns() + (std::int64_t{SCADA_REQUEST_LIFETIME_MAX_MS} *
                                 NANOSECONDS_PER_MILLISECOND);
    return request;
}

// `out` posts `request`, and `reader` takes it as `got`.
::testing::AssertionResult posted_and_taken(scada_queue* out,
                                            scada_queue* reader,
                                            const scada_write_request& request,
                                            scada_write_request& got) {
    if (const int code = scada_queue_post(out, &request, sizeof(request));
        code != SCADA_OK) {
        return ::testing::AssertionFailure() << "post refused: " << code;
    }
    if (const int code =
            scada_queue_next(reader, &got, sizeof(got), WAIT_LIMIT_MS);
        code != SCADA_OK) {
        return ::testing::AssertionFailure() << "not taken: " << code;
    }
    if (got.operation != request.operation ||
        got.select_request_id != request.select_request_id) {
        return ::testing::AssertionFailure()
               << "took operation " << int{got.operation} << " naming "
               << got.select_request_id;
    }
    return ::testing::AssertionSuccess();
}

// Issue #228: the first request of queue 0 is a SELECT, and an OPERATE and
// a CANCEL can name it. With the id (queue_id << 48) | position of layout
// version 1 its id was 0, the select_request_id that names no SELECT, and
// both posts were refused SCADA_E_INVALID.
TEST_F(CApi, TheFirstSelectOfQueueZeroCanBeOperatedAndCancelled) {
    static_assert(QUEUE_CMD == 0);
    start_host();
    Context web;
    Context driver;
    ASSERT_EQ(attach("io", driver), SCADA_OK);
    ASSERT_EQ(attach("web", web), SCADA_OK);
    scada_queue* out = nullptr;
    scada_queue* reader = nullptr;
    ASSERT_EQ(scada_queue_open(web.get(), "cmd.io.web", &out), SCADA_OK);
    ASSERT_EQ(scada_queue_open(driver.get(), "cmd.io.web", &reader), SCADA_OK);
    scada_write_request got{};
    ASSERT_TRUE(
        posted_and_taken(out, reader, operator_command(SCADA_OP_SELECT), got));
    const std::uint64_t selection = got.request_id;
    EXPECT_NE(selection, 0U);
    scada_write_request operate = operator_command(SCADA_OP_OPERATE);
    operate.select_request_id = selection;
    EXPECT_TRUE(posted_and_taken(out, reader, operate, got));
    scada_write_request cancel = operator_command(SCADA_OP_CANCEL);
    cancel.select_request_id = selection;
    EXPECT_TRUE(posted_and_taken(out, reader, cancel, got));
    scada_queue_close(reader);
    scada_queue_close(out);
}

TEST_F(CApi, NullArgumentsOfTheQueueFunctionsAreInvalid) {
    start_host();
    Context web;
    ASSERT_EQ(attach("web", web), SCADA_OK);
    scada_ctx* const ctx = web.get();
    scada_queue* queue = nullptr;
    EXPECT_EQ(scada_queue_open(nullptr, "events.io", &queue), SCADA_E_INVALID);
    EXPECT_EQ(scada_queue_open(ctx, nullptr, &queue), SCADA_E_INVALID);
    EXPECT_EQ(scada_queue_open(ctx, "events.io", nullptr), SCADA_E_INVALID);
    EXPECT_EQ(scada_queue_open(ctx, "events.none", &queue), SCADA_E_NOT_FOUND);
    EXPECT_EQ(queue, nullptr);
    ASSERT_EQ(scada_queue_open(ctx, "events.io", &queue), SCADA_OK);
    scada_event_record record{};
    EXPECT_EQ(scada_queue_post(nullptr, &record, sizeof(record)),
              SCADA_E_INVALID);
    EXPECT_EQ(scada_queue_post(queue, nullptr, sizeof(record)),
              SCADA_E_INVALID);
    EXPECT_EQ(scada_queue_next(nullptr, &record, sizeof(record), 0),
              SCADA_E_INVALID);
    EXPECT_EQ(scada_queue_next(queue, nullptr, sizeof(record), 0),
              SCADA_E_INVALID);
    EXPECT_EQ(scada_queue_next(queue, &record, sizeof(record), -1),
              SCADA_E_INVALID);
    EXPECT_EQ(scada_queue_next(queue, &record, sizeof(record) - 1, 0),
              SCADA_E_INVALID);
    EXPECT_EQ(scada_queue_ack(nullptr), SCADA_E_INVALID);
    scada_waitset* set = nullptr;
    ASSERT_EQ(scada_waitset_create(ctx, &set), SCADA_OK);
    EXPECT_EQ(scada_waitset_add_queue(nullptr, queue), SCADA_E_INVALID);
    EXPECT_EQ(scada_waitset_add_queue(set, nullptr), SCADA_E_INVALID);
    scada_waitset_destroy(set);
    scada_queue_close(nullptr);
    scada_queue_close(queue);
}

}  // namespace
