// scada-tagd's own report (configuration schemas 12.5, 13.5; decision
// D-232): the host attaches the owner `tagd` as any process attaches its
// owners, and `set_config` writes `sys.proc.tagd.config_id` and
// `config_state` and nothing else. Read here as any other process reads
// them, through the C API.

#include "scada/tag/generation_host.h"
#include "scada/tag/scada_tag.h"
#include "scada/tag/tag_set.h"
#include "scada/tag/types.h"

#include "attach_fixture.h"

#include "scada/common/clock.h"
#include "scada/common/status.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <bit>
#include <cstdint>
#include <ostream>
#include <string>
#include <string_view>
#include <vector>

namespace {

using scada::StatusCode;
using scada::tag::GenerationHost;
using scada::tag::OwnerDefinition;
using scada::tag::TagDefinition;
using scada::tag::TagSet;
using scada::tag::TagType;

constexpr std::string_view CONFIG_ID = "sys.proc.tagd.config_id";
constexpr std::string_view CONFIG_STATE = "sys.proc.tagd.config_state";
constexpr std::uint64_t FIRST_ID = 0x1234'5678'9abc'def0;
constexpr std::uint64_t SECOND_ID = 0x0fed'cba9'8765'4321;
constexpr std::int64_t APPLIED = 1;
constexpr std::int64_t REFUSED = 2;

// Both tags as a reader sees them after write number `write` of `set_config`.
struct Seen {
    std::uint32_t write = 0;
    std::uint64_t id = 0;
    std::int64_t state = 0;

    friend bool operator==(const Seen&, const Seen&) = default;
    friend std::ostream& operator<<(std::ostream& out, const Seen& seen) {
        return out << "write " << seen.write << ": id " << seen.id << ", state "
                   << seen.state;
    }
};

// A context of the C API, detached at the end of the scope.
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

private:
    scada_ctx* ctx_ = nullptr;
};

// A subscription, closed at the end of the scope.
class Subscription {
public:
    Subscription() = default;
    ~Subscription() { scada_sub_close(sub_); }
    Subscription(const Subscription&) = delete;
    Subscription& operator=(const Subscription&) = delete;
    Subscription(Subscription&&) = delete;
    Subscription& operator=(Subscription&&) = delete;

    [[nodiscard]] scada_sub** out() { return &sub_; }
    [[nodiscard]] scada_sub* get() const { return sub_; }

private:
    scada_sub* sub_ = nullptr;
};

class TagdOwner : public scada::tag::testing::AttachFixture {
protected:
    // The fixture's set with the owner `tagd` and its two tags, as stage 6
    // makes them (configuration schemas 12.3, 12.5).
    [[nodiscard]] static TagSet with_tagd_owner() {
        TagSet set = tag_set();
        set.owners.push_back(OwnerDefinition{
            .name = "tagd",
            .process = "tagd",
            .change_ring_capacity = scada::tag::MIN_CHANGE_RING_CAPACITY});
        set.tags.push_back(TagDefinition{.name = std::string(CONFIG_ID),
                                         .owner = "tagd",
                                         .type = TagType::UINT64});
        set.tags.push_back(TagDefinition{.name = std::string(CONFIG_STATE),
                                         .owner = "tagd",
                                         .type = TagType::INT64});
        return set;
    }

    // Attaches `web`, which owns no tag, as a reader, and resolves the two
    // tags.
    void attach_reader() {
        const std::string base_dir = base().string();
        const scada_attach_opts options{.base_dir = base_dir.c_str(),
                                        .retain_dir = nullptr,
                                        .tagd_uid = std::int64_t{uid()}};
        ASSERT_EQ(scada_tag_attach_opts("web", &options, reader_.out()),
                  SCADA_OK);
        ASSERT_EQ(
            scada_tag_resolve(reader_.get(), CONFIG_ID.data(), &config_id_),
            SCADA_OK);
        ASSERT_EQ(scada_tag_resolve(reader_.get(), CONFIG_STATE.data(),
                                    &config_state_),
                  SCADA_OK);
    }

    // The value of `handle` as the reader reads it, with scada-tagd's
    // heartbeat fresh so that its owner is not down.
    [[nodiscard]] scada_value read(std::uint32_t handle) {
        host().heartbeat(scada::monotonic_ns());
        scada_value value{};
        EXPECT_EQ(scada_tag_read(reader_.get(), handle, &value), SCADA_OK);
        return value;
    }

    [[nodiscard]] scada_ctx* reader() const { return reader_.get(); }
    [[nodiscard]] std::uint32_t config_id() const { return config_id_; }
    [[nodiscard]] std::uint32_t config_state() const { return config_state_; }

private:
    Context reader_;
    std::uint32_t config_id_ = SCADA_INVALID_HANDLE;
    std::uint32_t config_state_ = SCADA_INVALID_HANDLE;
};

// A value as any process writes one with no device time: GOOD,
// LOCAL_TIME, the source time the update time, within [earliest, latest].
void expect_local_report(const scada_value& value, std::int64_t earliest,
                         std::int64_t latest) {
    EXPECT_EQ(value.quality, SCADA_QUALITY_GOOD);
    EXPECT_EQ(value.quality_flags, SCADA_FLAG_LOCAL_TIME);
    EXPECT_GE(value.source_time_ns, earliest);
    EXPECT_LE(value.source_time_ns, latest);
    EXPECT_EQ(value.source_time_ns, value.update_time_ns);
}

// Both tags as any process reads a value it wrote with no device time:
// GOOD, LOCAL_TIME, the source time the update time, at one instant.
TEST_F(TagdOwner, TheReportIsReadThroughTheCApi) {
    start_host(with_tagd_owner());
    attach_reader();
    const scada_value before = read(config_state());
    EXPECT_EQ(before.quality, SCADA_QUALITY_BAD);
    EXPECT_NE(before.quality_flags & SCADA_FLAG_NOT_INIT, 0);

    const std::int64_t earliest = scada::realtime_ns();
    ASSERT_TRUE(host().set_config(FIRST_ID, APPLIED).ok());
    const std::int64_t latest = scada::realtime_ns();

    const scada_value id_value = read(config_id());
    const scada_value state_value = read(config_state());
    EXPECT_EQ(id_value.type, SCADA_TYPE_UINT64);
    EXPECT_EQ(id_value.value, FIRST_ID);
    EXPECT_EQ(state_value.type, SCADA_TYPE_INT64);
    EXPECT_EQ(std::bit_cast<std::int64_t>(state_value.value), APPLIED);
    expect_local_report(id_value, earliest, latest);
    expect_local_report(state_value, earliest, latest);
    EXPECT_EQ(id_value.update_mono_ns, state_value.update_mono_ns);
}

// A reader's ring gets exactly one change for each value that changed,
// the state before the id (#289); a value written again unchanged gets
// none.
TEST_F(TagdOwner, EachChangeIsOneRingEntry) {
    start_host(with_tagd_owner());
    attach_reader();
    Subscription sub;
    ASSERT_EQ(scada_sub_open(reader(), "tagd", sub.out()), SCADA_OK);

    ASSERT_TRUE(host().set_config(FIRST_ID, APPLIED).ok());
    host().heartbeat(scada::monotonic_ns());
    scada_change change{};
    ASSERT_EQ(scada_sub_next(sub.get(), &change, 0), SCADA_OK);
    EXPECT_EQ(change.handle, config_state());
    EXPECT_EQ(std::bit_cast<std::int64_t>(change.value), APPLIED);
    EXPECT_EQ(change.quality, SCADA_QUALITY_GOOD);
    EXPECT_EQ(change.quality_flags, SCADA_FLAG_LOCAL_TIME);
    ASSERT_EQ(scada_sub_next(sub.get(), &change, 0), SCADA_OK);
    EXPECT_EQ(change.handle, config_id());
    EXPECT_EQ(change.value, FIRST_ID);
    EXPECT_EQ(scada_sub_next(sub.get(), &change, 0), SCADA_E_TIMEOUT);

    // The same report again: nothing changed, no entry.
    ASSERT_TRUE(host().set_config(FIRST_ID, APPLIED).ok());
    EXPECT_EQ(scada_sub_next(sub.get(), &change, 0), SCADA_E_TIMEOUT);

    // Only the state changes: one entry, the state's.
    ASSERT_TRUE(host().set_config(FIRST_ID, REFUSED).ok());
    host().heartbeat(scada::monotonic_ns());
    ASSERT_EQ(scada_sub_next(sub.get(), &change, 0), SCADA_OK);
    EXPECT_EQ(change.handle, config_state());
    EXPECT_EQ(std::bit_cast<std::int64_t>(change.value), REFUSED);
    EXPECT_EQ(scada_sub_next(sub.get(), &change, 0), SCADA_E_TIMEOUT);

    scada_sub_stats_t stats{};
    ASSERT_EQ(scada_sub_stats(sub.get(), &stats), SCADA_OK);
    EXPECT_EQ(stats.received, 3U);
    EXPECT_EQ(stats.gaps, 0U);
}

// The writes of one report, as `seen` records them.
std::vector<Seen> writes_of(GenerationHost& host, std::vector<Seen>& seen,
                            std::uint64_t config_id, std::int64_t state) {
    seen.clear();
    EXPECT_TRUE(host.set_config(config_id, state).ok());
    return seen;
}

// The writes of #289, as a reader sees them after each one. The first
// report (the id never set): the state, then the id. Another id: 0, then
// the state, then the new id. The same id: the state alone. An id 0 is
// never reported.
TEST_F(TagdOwner, AnIdThatMovesGoesThroughZero) {
    std::vector<Seen> seen;
    use_after_config_write([&](std::uint32_t write) {
        seen.push_back(
            {write, read(config_id()).value,
             std::bit_cast<std::int64_t>(read(config_state()).value)});
    });
    start_host(with_tagd_owner());
    attach_reader();

    // The id has no value yet (NOT_INIT, read as 0).
    EXPECT_EQ(writes_of(host(), seen, FIRST_ID, APPLIED),
              (std::vector<Seen>{{1, 0, APPLIED}, {2, FIRST_ID, APPLIED}}));
    EXPECT_EQ(writes_of(host(), seen, SECOND_ID, REFUSED),
              (std::vector<Seen>{
                  {1, 0, APPLIED}, {2, 0, REFUSED}, {3, SECOND_ID, REFUSED}}));
    EXPECT_EQ(writes_of(host(), seen, SECOND_ID, APPLIED),
              (std::vector<Seen>{{1, SECOND_ID, APPLIED}}));

    seen.clear();
    EXPECT_EQ(host().set_config(0, APPLIED).code(),
              StatusCode::INVALID_ARGUMENT);
    EXPECT_TRUE(seen.empty());
}

// What a reader saw of the two tags at one write of the report.
struct SeenRecord {
    std::uint32_t write = 0;
    int id_quality = 0;
    int id_flags = 0;
    std::uint64_t id = 0;
    int state_quality = 0;
    std::int64_t state = 0;

    friend bool operator==(const SeenRecord&, const SeenRecord&) = default;
};

// What `reader` reads of the report's tags `id_handle` and `state_handle`
// at write `write`, read without a host: the start sequence calls it
// before the host exists.
SeenRecord seen_at(scada_ctx* reader, std::uint32_t id_handle,
                   std::uint32_t state_handle, std::uint32_t write) {
    scada_value id_read{};
    scada_value state_read{};
    EXPECT_EQ(scada_tag_read(reader, id_handle, &id_read), SCADA_OK);
    EXPECT_EQ(scada_tag_read(reader, state_handle, &state_read), SCADA_OK);
    return {.write = write,
            .id_quality = id_read.quality,
            .id_flags = id_read.quality_flags,
            .id = id_read.value,
            .state_quality = state_read.quality,
            .state = std::bit_cast<std::int64_t>(state_read.value)};
}

// Decision D-369 (#136 ruling c23.1, answer Q5): a restart of scada-tagd that
// reuses the generation marks its tags BAD with NOT_INIT before RUNNING, as
// any process's restart does, and then writes the report the previous life
// left again, as the first writes of this life: the state, then the id (the
// protocol of D-232 for an id never set). A reader of the previous life sees
// the id still marked when the state is written, and both GOOD after, with
// the times of this life; the next report goes on from them.
TEST_F(TagdOwner, AReusedGenerationMarksTheReportThenWritesItAgain) {
    start_host(with_tagd_owner());
    attach_reader();
    ASSERT_TRUE(host().set_config(FIRST_ID, APPLIED).ok());
    const std::int64_t first_life = read(config_id()).update_mono_ns;
    drop_host();

    std::vector<SeenRecord> seen;
    use_after_config_write([&](std::uint32_t write) {
        seen.push_back(seen_at(reader(), config_id(), config_state(), write));
    });
    start_host(with_tagd_owner());
    ASSERT_TRUE(host().reused());
    EXPECT_EQ(seen, (std::vector<SeenRecord>{
                        {1, SCADA_QUALITY_BAD,
                         SCADA_FLAG_NOT_INIT | SCADA_FLAG_LOCAL_TIME, FIRST_ID,
                         SCADA_QUALITY_GOOD, APPLIED},
                        {2, SCADA_QUALITY_GOOD, SCADA_FLAG_LOCAL_TIME, FIRST_ID,
                         SCADA_QUALITY_GOOD, APPLIED}}));
    // Written by this life, not left by the last.
    EXPECT_GT(std::min(read(config_id()).update_mono_ns,
                       read(config_state()).update_mono_ns),
              first_life);

    EXPECT_TRUE(host().set_config(SECOND_ID, APPLIED).ok());
    EXPECT_EQ(read(config_id()).value, SECOND_ID);
}

// Decision D-369: a previous life that never reported leaves nothing to
// write again; the tags keep the mark until the first report.
TEST_F(TagdOwner, AReusedGenerationWithoutAReportWritesNothing) {
    start_host(with_tagd_owner());
    attach_reader();
    drop_host();
    std::vector<std::uint32_t> writes;
    use_after_config_write(
        [&](std::uint32_t write) { writes.push_back(write); });
    start_host(with_tagd_owner());
    ASSERT_TRUE(host().reused());
    EXPECT_TRUE(writes.empty());
    const scada_value id_read = read(config_id());
    EXPECT_EQ(id_read.quality, SCADA_QUALITY_BAD);
    EXPECT_EQ(id_read.quality_flags,
              SCADA_FLAG_NOT_INIT | SCADA_FLAG_LOCAL_TIME);
}

// A tag set with no owner `tagd` (written before D-162): the host starts,
// and the report writes nothing.
TEST_F(TagdOwner, WithoutTheOwnerNothingIsWritten) {
    start_host();
    EXPECT_EQ(host().set_config(FIRST_ID, APPLIED).code(),
              StatusCode::NOT_FOUND);
}

// A tag of that name owned by another owner is never written: scada-tagd
// writes only the owner `tagd` (tag database section 6), and the report
// needs both of its tags.
TEST_F(TagdOwner, ATagOfAnotherOwnerIsNeverWritten) {
    TagSet set = with_tagd_owner();
    for (TagDefinition& tag : set.tags) {
        if (tag.name == CONFIG_STATE) {
            tag.owner = "io";
        }
    }
    start_host(set);
    attach_reader();
    EXPECT_EQ(host().set_config(FIRST_ID, APPLIED).code(),
              StatusCode::NOT_FOUND);
    EXPECT_NE(read(config_id()).quality_flags & SCADA_FLAG_NOT_INIT, 0);
    EXPECT_NE(read(config_state()).quality, SCADA_QUALITY_GOOD);
}

// A tag of the right name and owner but of another type is not taken:
// the report needs `config_id` UINT64 and `config_state` INT64, and the
// call then writes neither.
TEST_F(TagdOwner, ATagOfAnotherTypeIsNeverWritten) {
    TagSet set = with_tagd_owner();
    for (TagDefinition& tag : set.tags) {
        if (tag.name == CONFIG_STATE) {
            tag.type = TagType::UINT64;
        }
    }
    start_host(set);
    attach_reader();
    EXPECT_EQ(host().set_config(FIRST_ID, APPLIED).code(),
              StatusCode::NOT_FOUND);
    EXPECT_NE(read(config_id()).quality_flags & SCADA_FLAG_NOT_INIT, 0);
    EXPECT_NE(read(config_state()).quality_flags & SCADA_FLAG_NOT_INIT, 0);
}

}  // namespace
