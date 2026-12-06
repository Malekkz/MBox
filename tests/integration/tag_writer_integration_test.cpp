// The TagWriter of a channel worker and the writes of 9.1 against a real
// scada-tagd, in this process attached as `drv-test` (driver interface
// contract 9.1; decision D-142; delta 5 of the review of PR 150): a STRING
// write waits for the notify, a point without a tag is skipped, a refused
// write is counted, and 9.1 by owner slot keeps every value as stored, with
// SUBSTITUTED on a kept substitute (D-145). Within one delivery, every
// sample of a STRING point reaches the change ring, in order (#293, D-237).

#include "tagd_fixture.h"

#include "pending_texts.h"
#include "scada/common/status.h"
#include "scada/driver/channel_engine.h"
#include "scada/driver/compiled.h"
#include "scada/driver/plan.h"
#include "scada/driver/sample_processing.h"
#include "scada/driver/tag_value.h"
#include "scada/tag/scada_tag.h"
#include "scada/tag/types.h"
#include "scada/test/temp_directory.h"
#include "system_tags.h"
#include "tag_writer.h"

#include <gtest/gtest.h>

#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <bit>
#include <csignal>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace scada::test::driver_it {
namespace {

// NOLINTBEGIN(readability-magic-numbers,cppcoreguidelines-avoid-magic-numbers): the test data

using scada::driver::ProcessedSample;
using scada::driver::TagValue;
using scada::driver::TagWrite;
using scada::driver::detail::PendingRoom;
using scada::driver::detail::PointHandles;
using scada::driver::detail::PointSeeds;
using scada::driver::detail::SystemTags;
using scada::driver::detail::TagWriter;
using scada::driver::detail::write_owner_not_initialised;
using scada::test::tagd::RunningTagd;

constexpr mode_t BASE_DIR_MODE = 02750;

ProcessedSample good(TagValue value) {
    ProcessedSample sample;
    sample.write_tag = true;
    sample.tag = TagWrite{.value = value, .quality = tag::Quality::GOOD};
    return sample;
}

// A GOOD STRING sample with source time `time_ns`. The sample views `text`,
// so the caller keeps it alive until the write.
ProcessedSample text_sample(std::string_view text, std::int64_t time_ns) {
    ProcessedSample sample;
    sample.write_tag = true;
    sample.tag =
        TagWrite{.value = TagValue{.type = tag::TagType::STRING, .text = text},
                 .quality = tag::Quality::GOOD,
                 .source_time_ns = time_ns};
    return sample;
}

struct CloseSub {
    void operator()(scada_sub* sub) const noexcept { scada_sub_close(sub); }
};
using Sub = std::unique_ptr<scada_sub, CloseSub>;

// One change of the ring: its tag and source time.
struct Change {
    std::uint32_t handle = SCADA_INVALID_HANDLE;
    std::int64_t source_time_ns = 0;
};

bool operator==(const Change& lhs, const Change& rhs) {
    return lhs.handle == rhs.handle && lhs.source_time_ns == rhs.source_time_ns;
}

// The changes of `all` whose tag is one of `tags`, in order.
std::vector<Change> of_tags(const std::vector<Change>& all,
                            std::initializer_list<std::uint32_t> tags) {
    std::vector<Change> kept;
    for (const Change& change : all) {
        if (std::find(tags.begin(), tags.end(), change.handle) != tags.end()) {
            kept.push_back(change);
        }
    }
    return kept;
}

// The changes `sub` holds now; written by this thread, so none is still on
// its way. A gap or an error ends the list with a change of handle 0.
std::vector<Change> changes(scada_sub* sub) {
    std::vector<Change> out;
    scada_change change{};
    for (;;) {
        const int code = scada_sub_next(sub, &change, 0);
        if (code == SCADA_E_TIMEOUT) {
            return out;
        }
        if (code != SCADA_OK) {
            out.push_back(Change{.handle = 0, .source_time_ns = code});
            return out;
        }
        out.push_back(Change{.handle = change.handle,
                             .source_time_ns = change.source_time_ns});
    }
}

class TagWriterTest : public ::testing::Test {
protected:
    void SetUp() override {
        std::optional<scada::test::TempDirectory> temp =
            scada::test::TempDirectory::create("scada-tag-writer-it-");
        if (!temp.has_value()) {
            FAIL() << "no temporary directory";
        }
        temp_.emplace(std::move(*temp));
        const std::filesystem::path base = temp_->path() / "base";
        std::filesystem::create_directory(base);
        ASSERT_EQ(::chmod(base.c_str(), BASE_DIR_MODE), 0);
        const std::string uid = std::to_string(::geteuid());
        const std::string path = (temp_->path() / "tag-set.json").string();
        std::ofstream file(path);
        file << R"({"format": 1, "heartbeat_check_ms": 50, "processes": [)"
             << R"({"name": "tagd", "uid": )" << uid << "}, "
             << R"({"name": "drv-test", "uid": )" << uid
             << R"(, "heartbeat_timeout_ms": 1500}, )"
             << R"({"name": "other", "uid": )" << uid
             << R"(, "heartbeat_timeout_ms": 1500}], "owners": [)"
             << R"({"name": "drv-test", "process": "drv-test", )"
             << R"("change_ring_capacity": 1024}, )"
             << R"({"name": "other", "process": "other", )"
             << R"("change_ring_capacity": 1024}], "queues": [], "tags": [)"
             << R"({"name": "d1.v", "owner": "drv-test", "type": "int64"}, )"
             << R"({"name": "d1.s", "owner": "drv-test", "type": "string"}, )"
             << R"({"name": "d1.s2", "owner": "drv-test", "type": "string"}, )"
             << R"({"name": "d1.s3", "owner": "drv-test", "type": "string"}, )"
             << R"({"name": "o.v", "owner": "other", "type": "int64"}]})"
             << "\n";
        file.close();
        std::optional<RunningTagd> tagd =
            scada::test::tagd::ready_tagd(path, base.string());
        if (!tagd.has_value()) {
            FAIL() << "scada-tagd did not start";
        }
        tagd_.emplace(std::move(*tagd));
        const scada_attach_opts options{.base_dir = base.c_str(),
                                        .retain_dir = nullptr,
                                        .tagd_uid = std::int64_t{::geteuid()}};
        ASSERT_EQ(scada_tag_attach_opts("drv-test", &options, &ctx_), SCADA_OK);
        for (auto [name, out] :
             {std::pair{"d1.v", &number_}, std::pair{"d1.s", &text_},
              std::pair{"d1.s2", &text2_}, std::pair{"d1.s3", &text3_},
              std::pair{"o.v", &theirs_}}) {
            ASSERT_EQ(scada_tag_resolve(ctx_, name, out), SCADA_OK) << name;
        }
        scada_tag_info_t info{};
        ASSERT_EQ(scada_tag_info(ctx_, number_, &info), SCADA_OK);
        owner_ = info.owner_index;
        ASSERT_EQ(scada_tag_info(ctx_, theirs_, &info), SCADA_OK);
        other_ = info.owner_index;
    }

    void TearDown() override {
        if (ctx_ != nullptr) {
            scada_tag_detach(ctx_);
        }
        tagd_.reset();
        temp_.reset();
    }

    // A room for `texts` STRING writes a step and `bytes` bytes of copied
    // text, for a writer of `handles` point handles; none for no text.
    static PendingRoom room_of(std::size_t texts, std::size_t handles,
                               std::size_t bytes) {
        PendingRoom room;
        if (texts > 0) {
            room.texts.reserve(texts);
            room.bytes.resize(bytes);
            room.last.assign(handles, scada::driver::detail::NO_PENDING);
        }
        return room;
    }

    // The writer of device 0's points: d1.v, a point without a tag, d1.s
    // and a tag of another process, with room for `strings` STRING writes
    // a step.
    TagWriter writer(std::size_t strings = 1) {
        return TagWriter(ctx_,
                         PointHandles{.handles = {number_, SCADA_INVALID_HANDLE,
                                                  text_, theirs_},
                                      .first = {0}},
                         room_of(strings, 4, strings * SCADA_STRING_MAX), {});
    }

    // The writer of device 0's points d1.s, d1.s2, d1.s3 and d1.v, with
    // room for `texts` STRING writes a step and `bytes` of copied text.
    TagWriter text_writer(std::size_t texts,
                          std::size_t bytes = SCADA_STRING_MAX) {
        return TagWriter(
            ctx_,
            PointHandles{.handles = {text_, text2_, text3_, number_},
                         .first = {0}},
            room_of(texts, 4, bytes), {});
    }

    // A subscription to the changes of this process's tags from now on.
    [[nodiscard]] Sub subscribe() const {
        scada_sub* sub = nullptr;
        EXPECT_EQ(scada_sub_open(ctx_, "drv-test", &sub), SCADA_OK);
        return Sub(sub);
    }

    [[nodiscard]] std::string text(std::uint32_t tag) const {
        std::array<char, SCADA_STRING_MAX> buffer{};
        std::size_t length = 0;
        if (scada_tag_read_string(ctx_, tag, buffer.data(), buffer.size(),
                                  &length, nullptr) != SCADA_OK) {
            return "<unreadable>";
        }
        return {buffer.data(), length};
    }
    [[nodiscard]] std::string text() const { return text(text_); }

    [[nodiscard]] scada_value value(std::uint32_t tag) const {
        scada_value out{};
        (void)scada_tag_read(ctx_, tag, &out);  // a failed read gives BAD 0
        return out;
    }

    [[nodiscard]] scada_value number() const { return value(number_); }
    [[nodiscard]] scada_ctx* ctx() const { return ctx_; }
    [[nodiscard]] std::uint32_t text_handle(std::size_t which) const {
        return std::array{text_, text2_, text3_}.at(which);
    }
    [[nodiscard]] scada_value text_value() const { return value(text_); }
    [[nodiscard]] Status not_initialise_ours() const {
        return write_owner_not_initialised(ctx_, owner_);
    }
    [[nodiscard]] Status not_initialise_theirs() const {
        return write_owner_not_initialised(ctx_, other_);
    }

private:
    std::optional<scada::test::TempDirectory> temp_;
    std::optional<RunningTagd> tagd_;
    scada_ctx* ctx_ = nullptr;
    std::uint32_t number_ = SCADA_INVALID_HANDLE;
    std::uint32_t text_ = SCADA_INVALID_HANDLE;
    std::uint32_t text2_ = SCADA_INVALID_HANDLE;
    std::uint32_t text3_ = SCADA_INVALID_HANDLE;
    std::uint32_t theirs_ = SCADA_INVALID_HANDLE;
    std::uint16_t owner_ = 0;
    std::uint16_t other_ = 0;
};

TEST_F(TagWriterTest, AStringWaitsForTheNotifyAndAPointWithoutATagIsSkipped) {
    TagWriter tags = writer();
    tags.write_point(0, 0, good(scada::driver::int64_value(7)));
    tags.write_point(0, 1, good(scada::driver::int64_value(9)));  // no tag
    tags.write_point(0, 2,
                     good(TagValue{.type = tag::TagType::STRING, .text = "a"}));
    // A second write of the same tag in one step replaces the first.
    tags.write_point(
        0, 2, good(TagValue{.type = tag::TagType::STRING, .text = "abc"}));
    EXPECT_EQ(std::bit_cast<std::int64_t>(number().value), 7);
    EXPECT_NE(text(), "abc");  // not before the notify
    tags.notify();
    EXPECT_EQ(text(), "abc");
    EXPECT_EQ(text_value().quality, SCADA_QUALITY_GOOD);
    EXPECT_EQ(tags.refused(), 0U);
}

TEST_F(TagWriterTest, AWriteTheLibraryRefusesIsCounted) {
    TagWriter tags = writer();
    tags.write_point(0, 3, good(scada::driver::int64_value(5)));  // not ours
    EXPECT_EQ(tags.refused(), 1U);
}

// D-237: the room is the STRING points plus the largest delivery, the
// larger of a request's points and a device's points (the engine's sink);
// none without a STRING point.
TEST_F(TagWriterTest, ThePendingRoomIsTheStringsAndTheLargestDelivery) {
    using scada::driver::CompiledChannel;
    using scada::driver::CompiledDevice;
    using scada::driver::CompiledPoint;
    using scada::driver::Request;
    // A device of points of these types.
    const auto device = [](std::initializer_list<tag::TagType> types) {
        CompiledDevice made;
        for (const tag::TagType type : types) {
            CompiledPoint& point = made.points.emplace_back();
            point.rules.tag_type = type;
        }
        return made;
    };
    constexpr tag::TagType NUMBER = tag::TagType::INT64;
    constexpr tag::TagType TEXT = tag::TagType::STRING;
    CompiledChannel channel;
    channel.devices.push_back(device({NUMBER, NUMBER, NUMBER, NUMBER, NUMBER}));
    channel.devices[0].plan.requests.push_back(Request{.points = {0, 1}});
    channel.devices.push_back(device({TEXT, NUMBER, TEXT}));
    EXPECT_EQ(scada::driver::delivery_capacity(channel), 5U);
    EXPECT_EQ(scada::driver::detail::pending_capacity(channel), 2U + 5U);
    // A request larger than its device (a protocol's own answer).
    channel.devices[1].plan.requests.push_back(
        Request{.points = {0, 1, 2, 0, 1, 2, 0}});
    EXPECT_EQ(scada::driver::detail::pending_capacity(channel), 2U + 7U);
    channel.devices[1] = device({NUMBER});
    EXPECT_EQ(scada::driver::detail::pending_capacity(channel), 0U);
}

// #293: three samples of one STRING point in one delivery are three
// changes of its tag, in the order of the samples; the tag ends with the
// last.
TEST_F(TagWriterTest, EverySampleOfAStringInOneDeliveryIsAChange) {
    TagWriter tags = text_writer(1 + 3);  // pending_capacity: 1 + delivery 3
    const Sub sub = subscribe();
    tags.delivery_begins();
    tags.write_point(0, 0, text_sample("first", 101));
    tags.write_point(0, 0, text_sample("second", 102));
    tags.write_point(0, 0, text_sample("third", 103));
    tags.delivery_ends();
    EXPECT_TRUE(changes(sub.get()).empty());  // not before the notify
    tags.notify();
    const std::uint32_t tag = text_handle(0);
    EXPECT_EQ(changes(sub.get()),
              (std::vector<Change>{{tag, 101}, {tag, 102}, {tag, 103}}));
    EXPECT_EQ(text(), "third");
    EXPECT_EQ(tags.refused(), 0U);
}

// D-237 at the sink's full capacity: every STRING point already has a
// pending write from outside the delivery, then a delivery as large as the
// sink mixes the three points, with repeats, and a number point. The
// first sample of a point replaces its earlier write; each repeat gets its
// own; a write after the delivery replaces the point's last. The room of
// pending_capacity holds it, and nothing is refused.
TEST_F(TagWriterTest, AFullDeliveryMixingStringsKeepsEveryRepeat) {
    constexpr std::size_t STRINGS = 3;
    constexpr std::size_t DELIVERY = 12;  // the sink's capacity
    TagWriter tags = text_writer(STRINGS + DELIVERY);
    const Sub sub = subscribe();
    for (std::uint32_t point = 0; point < STRINGS; ++point) {
        tags.write_point(0, point, text_sample("before", 1));  // replaced
    }
    // Points by sample; 3 is d1.v.
    constexpr std::array<std::uint32_t, DELIVERY> POINTS{0, 1, 0, 2, 3, 0,
                                                         1, 1, 2, 0, 3, 2};
    // Sample `index`: d1.v's value is the index, a string's text "s" and
    // the index, its source time 100 + index.
    std::array<std::string, DELIVERY> texts;
    const auto sample = [&](std::size_t index) {
        const auto number = static_cast<std::int64_t>(index);
        if (POINTS.at(index) == 3) {
            return good(scada::driver::int64_value(number));
        }
        texts.at(index) = "s" + std::to_string(index);
        return text_sample(texts.at(index), 100 + number);
    };
    tags.delivery_begins();
    for (std::size_t index = 0; index < POINTS.size(); ++index) {
        tags.write_point(0, POINTS.at(index), sample(index));
    }
    tags.delivery_ends();
    tags.write_point(0, 2, text_sample("after", 999));  // replaces s11
    tags.notify();
    EXPECT_EQ(tags.refused(), 0U);
    // The number point's changes are written at once, the strings' at the
    // notify, in the order of their pending writes.
    const std::uint32_t first = text_handle(0);
    const std::uint32_t second = text_handle(1);
    const std::uint32_t third = text_handle(2);
    const std::vector<Change> strings =
        of_tags(changes(sub.get()), {first, second, third});
    // The three earlier writes were replaced in place by each point's
    // first sample (indexes 0, 1, 3), then the repeats follow in order.
    EXPECT_EQ(strings, (std::vector<Change>{{first, 100},
                                            {second, 101},
                                            {third, 103},
                                            {first, 102},
                                            {first, 105},
                                            {second, 106},
                                            {second, 107},
                                            {third, 108},
                                            {first, 109},
                                            {third, 999}}));
    EXPECT_EQ(text(first), "s9");
    EXPECT_EQ(text(second), "s7");
    EXPECT_EQ(text(third), "after");
}

// A write outside a delivery, and one in another delivery of the same
// step, replace the tag's last pending write.
TEST_F(TagWriterTest, AWriteOutsideTheDeliveryReplacesTheLast) {
    TagWriter tags = text_writer(1 + 2);
    const Sub sub = subscribe();
    tags.delivery_begins();
    tags.write_point(0, 0, text_sample("one", 1));
    tags.write_point(0, 0, text_sample("two", 2));
    tags.delivery_ends();
    tags.delivery_begins();
    tags.write_point(0, 0, text_sample("three", 3));  // replaces "two"
    tags.delivery_ends();
    tags.write_point(0, 0, text_sample("four", 4));  // replaces "three"
    tags.notify();
    const std::uint32_t tag = text_handle(0);
    EXPECT_EQ(changes(sub.get()), (std::vector<Change>{{tag, 1}, {tag, 4}}));
    EXPECT_EQ(text(), "four");
}

// At a reload the pending writes are written first, while the old
// engine's texts they view are alive, and the new room is swapped in
// (D-238); the old room goes back to the main thread.
TEST_F(TagWriterTest, AReloadWritesThePendingWritesThenTakesTheNewRoom) {
    TagWriter tags = text_writer(1);
    const Sub sub = subscribe();
    tags.write_point(0, 0, text_sample("kept", 1));
    PointHandles handles{.handles = {text_handle(0), text_handle(1)},
                         .first = {0}};
    SystemTags system(ctx(), {});
    PendingRoom room = room_of(4, handles.handles.size(), SCADA_STRING_MAX);
    tags.write_pending();
    tags.rebind(handles, system, room);
    EXPECT_EQ(room.texts.capacity(), 1U);  // the old room, back to the caller
    tags.delivery_begins();
    tags.write_point(0, 1, text_sample("x", 2));
    tags.write_point(0, 1, text_sample("y", 3));
    tags.write_point(0, 1, text_sample("z", 4));
    tags.delivery_ends();
    tags.notify();
    const std::uint32_t first = text_handle(0);
    const std::uint32_t second = text_handle(1);
    EXPECT_EQ(changes(sub.get()),
              (std::vector<Change>{
                  {first, 1}, {second, 2}, {second, 3}, {second, 4}}));
    EXPECT_EQ(text(first), "kept");
    EXPECT_EQ(tags.refused(), 0U);
}

// A STRING point written in two steps in a row is two changes: the notify
// of the first step forgets the point's pending write, so the second step
// gets a write of its own (the committee on PR 295, C++ S1).
TEST_F(TagWriterTest, AStringWrittenInTwoStepsIsTwoChanges) {
    TagWriter tags = text_writer(1 + 1);
    const Sub sub = subscribe();
    tags.delivery_begins();
    tags.write_point(0, 0, text_sample("one", 1));
    tags.delivery_ends();
    tags.notify();
    tags.delivery_begins();
    tags.write_point(0, 0, text_sample("two", 2));
    tags.delivery_ends();
    tags.notify();
    tags.write_point(0, 0, text_sample("three", 3));  // outside a delivery
    tags.notify();
    const std::uint32_t tag = text_handle(0);
    EXPECT_EQ(changes(sub.get()),
              (std::vector<Change>{{tag, 1}, {tag, 2}, {tag, 3}}));
    EXPECT_EQ(text(), "three");
    EXPECT_EQ(tags.refused(), 0U);
}

// A reload to fewer points while a STRING write of a point past the new
// ones is pending: the write is written before the rebind, by its handle,
// and the new, shorter index is not touched at the old position (the
// committee on PR 295, C++ S2; the sanitizer runs see an access past it).
TEST_F(TagWriterTest, AReloadToFewerPointsKeepsAPendingWrite) {
    TagWriter tags = text_writer(3 + 1);
    const Sub sub = subscribe();
    tags.write_point(0, 2, text_sample("old", 1));  // d1.s3, slot 2
    PointHandles handles{.handles = {text_handle(0)}, .first = {0}};
    SystemTags system(ctx(), {});
    PendingRoom room = room_of(1 + 1, handles.handles.size(), SCADA_STRING_MAX);
    tags.write_pending();
    tags.rebind(handles, system, room);
    tags.notify();
    tags.write_point(0, 0, text_sample("new", 2));
    tags.notify();
    EXPECT_EQ(changes(sub.get()),
              (std::vector<Change>{{text_handle(2), 1}, {text_handle(0), 2}}));
    EXPECT_EQ(text(text_handle(2)), "old");
    EXPECT_EQ(text(), "new");
    EXPECT_EQ(tags.refused(), 0U);
}

// The engine's text of a point, as the writer sees it: one buffer that
// each VALUE sample overwrites in place, as PointState::text is (D-238).
class HeldText {
public:
    // The sample that writes the held text as it is now, with `quality`.
    [[nodiscard]] ProcessedSample sample(tag::Quality quality,
                                         std::int64_t time_ns) const {
        ProcessedSample out;
        out.write_tag = true;
        out.tag = TagWrite{
            .value = TagValue{.type = tag::TagType::STRING,
                              .text = std::string_view(text_.data(), length_)},
            .quality = quality,
            .source_time_ns = time_ns};
        return out;
    }
    // A VALUE sample's text replaces it, in the same bytes.
    void set(std::string_view text) {
        length_ = std::min(text.size(), text_.size());
        std::copy_n(text.data(), length_, text_.data());
    }

private:
    std::array<char, SCADA_STRING_MAX> text_{};
    std::size_t length_ = 0;
};

// A repeat after a NO_VALUE or BAD sample of the same point in one
// delivery keeps the old text in the earlier write: sample_begins copies
// the view before the VALUE sample overwrites the engine's text, and the
// VALUE samples' texts are copies of their own (the committee's ruling on
// PR 295, A; D-238).
TEST_F(TagWriterTest, ARepeatAfterANonValueSampleKeepsTheOldText) {
    constexpr std::size_t NO_TEXT = scada::driver::TagSink::NO_TEXT;
    TagWriter tags = text_writer(1 + 4, (2 * 3) + SCADA_STRING_MAX);
    const Sub sub = subscribe();
    HeldText held;
    held.set("old");
    tags.write_point(0, 0, held.sample(tag::Quality::GOOD, 1));  // a view
    tags.delivery_begins();
    tags.sample_begins(0, 0, NO_TEXT);  // NO_VALUE: the text stays
    tags.write_point(0, 0, held.sample(tag::Quality::BAD, 2));
    tags.sample_begins(0, 0, 3);  // VALUE "new": the view above is copied
    held.set("new");
    tags.write_point(0, 0, held.sample(tag::Quality::GOOD, 3));
    tags.sample_begins(0, 0, NO_TEXT);  // BAD from processing
    tags.write_point(0, 0, held.sample(tag::Quality::BAD, 4));
    tags.sample_begins(0, 0, 3);  // VALUE "two"
    held.set("two");
    tags.write_point(0, 0, held.sample(tag::Quality::GOOD, 5));
    tags.delivery_ends();
    held.set("xyz");  // overwritten after the delivery, as no engine does
    tags.notify();
    const std::uint32_t tag = text_handle(0);
    EXPECT_EQ(changes(sub.get()),
              (std::vector<Change>{{tag, 2}, {tag, 3}, {tag, 4}, {tag, 5}}));
    EXPECT_EQ(text(), "two");  // a copy: the engine's text is "xyz" now
    EXPECT_EQ(tags.refused(), 0U);
}

// More pending writes than the room pending_capacity gives is a broken
// invariant, not outside input: the process ends (scada::panic). A plain
// fork, since the checks ban the `goto` of a gtest death test.
TEST_F(TagWriterTest, AStringPastTheReservedRoomEndsTheProcess) {
    // `texts` of room, then `writes` samples of d1.s in one delivery.
    const auto ends = [this](std::size_t texts, int writes) {
        const pid_t child = ::fork();
        if (child == 0) {
            TagWriter tags = text_writer(texts);
            tags.delivery_begins();
            for (int write = 0; write < writes; ++write) {
                tags.write_point(0, 0, text_sample("text", write));
            }
            ::_exit(0);
        }
        int status = 0;
        return child > 0 && ::waitpid(child, &status, 0) == child &&
               !WIFEXITED(status) && WTERMSIG(status) == SIGABRT;
    };
    EXPECT_FALSE(ends(2, 2));  // within the room
    EXPECT_TRUE(ends(1, 2));   // a repeat past it
    EXPECT_TRUE(ends(0, 1));   // a writer made without a STRING point
}

// A rebind with a write pending, and more copied text than the arena: each
// a broken invariant that ends the process (D-238).
TEST_F(TagWriterTest, ARebindWithAWritePendingOrAFullArenaEndsTheProcess) {
    const auto ends = [this](bool rebind) {
        const pid_t child = ::fork();
        if (child == 0) {
            TagWriter tags = text_writer(4, 3);
            if (rebind) {
                tags.write_point(0, 0, text_sample("pending", 1));
                PointHandles handles{.handles = {text_handle(0)}, .first = {0}};
                SystemTags system(ctx(), {});
                PendingRoom room = room_of(2, 1, 3);
                tags.rebind(handles, system, room);
            } else {
                tags.delivery_begins();
                tags.sample_begins(0, 0, 4);
                tags.write_point(0, 0, text_sample("four", 1));  // 4 > 3
            }
            ::_exit(0);
        }
        int status = 0;
        return child > 0 && ::waitpid(child, &status, 0) == child &&
               !WIFEXITED(status) && WTERMSIG(status) == SIGABRT;
    };
    EXPECT_TRUE(ends(true));
    EXPECT_TRUE(ends(false));
}

TEST_F(TagWriterTest, NineOneByOwnerSlotKeepsEveryValueAsStored) {
    TagWriter tags = writer();
    tags.write_point(0, 0, good(scada::driver::int64_value(7)));
    tags.write_point(
        0, 2, good(TagValue{.type = tag::TagType::STRING, .text = "kept"}));
    tags.notify();
    ASSERT_TRUE(not_initialise_ours().ok());
    const scada_value number = this->number();
    EXPECT_TRUE(number.quality == SCADA_QUALITY_BAD &&
                (number.quality_flags & SCADA_FLAG_NOT_INIT) != 0 &&
                std::bit_cast<std::int64_t>(number.value) == 7);
    EXPECT_EQ(text(), "kept");
    EXPECT_NE(text_value().quality_flags & SCADA_FLAG_NOT_INIT, 0);
    // Another process's owner is refused: the start would fail.
    EXPECT_FALSE(not_initialise_theirs().ok());
}

// The writes of 9.1 keep SUBSTITUTED with a kept substitute value, and
// only with one (D-145; review R1 of PR 157).
TEST_F(TagWriterTest, NineOneKeepsSubstitutedWithTheValue) {
    TagWriter tags = writer();
    ProcessedSample substitute = good(scada::driver::int64_value(4));
    substitute.tag.quality = tag::Quality::UNCERTAIN;
    substitute.tag.flags = tag::to_raw(tag::QualityFlag::SUBSTITUTED);
    tags.write_point(0, 0, substitute);
    tags.write_point(
        0, 2, good(TagValue{.type = tag::TagType::STRING, .text = "read"}));
    tags.notify();
    ASSERT_TRUE(not_initialise_ours().ok());
    const scada_value number = this->number();
    EXPECT_EQ(number.quality, SCADA_QUALITY_BAD);
    EXPECT_EQ(std::bit_cast<std::int64_t>(number.value), 4);
    // LOCAL_TIME is the library's: the write gave no source time.
    EXPECT_EQ(number.quality_flags & ~SCADA_FLAG_LOCAL_TIME,
              SCADA_FLAG_NOT_INIT | SCADA_FLAG_SUBSTITUTED);
    EXPECT_EQ(text_value().quality_flags & SCADA_FLAG_SUBSTITUTED, 0);
}

// What TagWriter::seed hands over, by point of device 0.
class RecordedSeeds final : public PointSeeds {
public:
    struct Seed {
        std::uint32_t point = 0;
        TagValue stored{};
        std::string text;  // `stored.text` is borrowed only for the call
        bool substituted = false;
    };

    void seed_point(std::uint32_t device, std::uint32_t point,
                    const TagValue& stored,
                    bool substituted) noexcept override {
        if (device == 0) {
            seeds_.push_back(Seed{.point = point,
                                  .stored = stored,
                                  .text = std::string(stored.text),
                                  .substituted = substituted});
        }
    }

    [[nodiscard]] const std::vector<Seed>& seeds() const { return seeds_; }

private:
    std::vector<Seed> seeds_;
};

// The restart path (review R1 of PR 157): after 9.1, a tag that holds a
// substitute is seeded with SUBSTITUTED, and a tag that holds a value read
// from the device without it.
TEST_F(TagWriterTest, ASeedCarriesSubstitutedFromTheStoredValue) {
    TagWriter tags = writer();
    ProcessedSample substitute = good(scada::driver::int64_value(4));
    substitute.tag.quality = tag::Quality::UNCERTAIN;
    substitute.tag.flags = tag::to_raw(tag::QualityFlag::SUBSTITUTED);
    tags.write_point(0, 0, substitute);
    tags.write_point(
        0, 2, good(TagValue{.type = tag::TagType::STRING, .text = "read"}));
    tags.notify();
    ASSERT_TRUE(not_initialise_ours().ok());
    scada::driver::CompiledChannel channel;
    channel.devices.resize(1);
    channel.devices[0].points.resize(4);
    RecordedSeeds recorded;
    tags.seed(recorded, channel);
    // Point 1 has no tag; point 3's tag is another process's, read all the
    // same.
    ASSERT_EQ(recorded.seeds().size(), 3U);
    EXPECT_EQ(recorded.seeds()[0].point, 0U);
    EXPECT_EQ(recorded.seeds()[0].stored.i, 4);
    EXPECT_TRUE(recorded.seeds()[0].substituted);
    EXPECT_EQ(recorded.seeds()[1].point, 2U);
    EXPECT_EQ(recorded.seeds()[1].text, "read");
    EXPECT_FALSE(recorded.seeds()[1].substituted);
}

// NOLINTEND(readability-magic-numbers,cppcoreguidelines-avoid-magic-numbers)

}  // namespace
}  // namespace scada::test::driver_it
