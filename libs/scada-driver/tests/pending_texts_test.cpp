#include "pending_texts.h"

#include "scada/driver/channel_engine.h"
#include "scada/driver/compiled.h"
#include "scada/driver/plan.h"
#include "scada/driver/protocol.h"
#include "scada/driver/sample_processing.h"
#include "scada/driver/tag_value.h"
#include "scada/tag/scada_tag.h"
#include "scada/tag/types.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace scada::driver::detail {
namespace {

constexpr std::size_t NO_TEXT = TagSink::NO_TEXT;

// A room of `texts` writes and `bytes` of arena for `handles` points.
PendingRoom room_of(std::size_t texts, std::size_t handles, std::size_t bytes) {
    PendingRoom room;
    room.texts.reserve(texts);
    room.bytes.resize(bytes);
    room.last.assign(handles, NO_PENDING);
    return room;
}

// The engine's text of a point: one buffer each VALUE sample overwrites
// in place, as PointState::text is (D-238).
class HeldText {
public:
    [[nodiscard]] TagWrite write(tag::Quality quality,
                                 std::int64_t time_ns) const {
        return TagWrite{
            .value = TagValue{.type = tag::TagType::STRING,
                              .text = std::string_view(text_.data(), length_)},
            .quality = quality,
            .source_time_ns = time_ns};
    }
    void set(std::string_view text) {
        length_ = std::min(text.size(), text_.size());
        std::copy_n(text.data(), length_, text_.data());
    }

private:
    std::array<char, SCADA_STRING_MAX> text_{};
    std::size_t length_ = 0;
};

// One drained write: its text and source time.
struct Drained {
    std::string text;
    std::int64_t time_ns = 0;
};

bool operator==(const Drained& lhs, const Drained& rhs) {
    return lhs.text == rhs.text && lhs.time_ns == rhs.time_ns;
}

std::vector<Drained> drain(PendingTexts& texts) {
    std::vector<Drained> out;
    texts.drain([&out](const PendingText& text) {
        out.push_back(Drained{.text = std::string(text.text, text.length),
                              .time_ns = text.source_time_ns});
    });
    return out;
}

// A repeat after a NO_VALUE or BAD sample of the same point in one
// delivery keeps the old text in the earlier write (the committee's ruling
// on PR 295; D-238).
TEST(PendingTexts, ARepeatAfterANonValueSampleKeepsTheOldText) {
    PendingTexts texts(room_of(1 + 4, 1, (2 * 3) + SCADA_STRING_MAX));
    HeldText held;
    held.set("old");
    texts.delivery_begins();
    texts.sample_begins(0, NO_TEXT);  // NO_VALUE: the text stays
    texts.add(0, held.write(tag::Quality::BAD, 1));
    texts.sample_begins(0, 3);  // VALUE "new": the view above is copied
    held.set("new");
    texts.add(0, held.write(tag::Quality::GOOD, 2));
    texts.sample_begins(0, NO_TEXT);  // BAD from processing: a view
    texts.add(0, held.write(tag::Quality::BAD, 3));
    texts.sample_begins(0, 3);  // VALUE "two": the view above is copied
    held.set("two");
    texts.add(0, held.write(tag::Quality::GOOD, 4));
    texts.delivery_ends();
    // "old" once for the view, "new" and "two"; the BAD write after "new"
    // shows the copy of "new".
    EXPECT_EQ(texts.arena_used(), 3U + 3U + 3U);
    EXPECT_EQ(
        drain(texts),
        (std::vector<Drained>{{"old", 1}, {"new", 2}, {"new", 3}, {"two", 4}}));
    EXPECT_EQ(texts.arena_used(), 0U);
    EXPECT_TRUE(texts.empty());
}

// A write outside a delivery views the engine's text; the delivery's first
// write of the point replaces it, and nothing is copied for a sample that
// leaves the text (D-237, D-238).
TEST(PendingTexts, AWriteOutsideADeliveryIsAViewTheDeliveryReplaces) {
    PendingTexts texts(room_of(1 + 2, 1, 2 + SCADA_STRING_MAX));
    HeldText held;
    held.set("ab");
    texts.add(0, held.write(tag::Quality::BAD, 1));  // a view
    EXPECT_EQ(texts.arena_used(), 0U);
    texts.delivery_begins();
    texts.sample_begins(0, 2);  // not copied: replaced by the next write
    EXPECT_EQ(texts.arena_used(), 0U);
    held.set("cd");
    texts.add(0, held.write(tag::Quality::GOOD, 2));
    texts.delivery_ends();
    EXPECT_EQ(texts.size(), 1U);
    EXPECT_EQ(texts.arena_used(), 2U);
    held.set("zz");
    EXPECT_EQ(drain(texts), (std::vector<Drained>{{"cd", 2}}));
}

// A VALUE sample whose processing kept the old text (a raw value that is
// not a string: text_bytes 0) is a view, not a copy of the old text: the
// arena holds only text from the samples' bytes.
TEST(PendingTexts, AValueSampleThatKeptTheTextIsAView) {
    PendingTexts texts(room_of(1 + 1, 1, 0));
    HeldText held;
    held.set("held");
    texts.delivery_begins();
    texts.sample_begins(0, 0);
    texts.add(0, held.write(tag::Quality::BAD, 1));
    texts.delivery_ends();
    EXPECT_EQ(texts.arena_used(), 0U);
    EXPECT_EQ(drain(texts), (std::vector<Drained>{{"held", 1}}));
}

// [p: NO_VALUE, p: VALUE "x"] for each STRING point up to min(bound,
// delivery, points), the most copies of viewed texts the arena's second
// part holds: each NO_VALUE write keeps its point's old text of 250
// bytes, the arena is filled to its last byte and not past it. One more
// point's VALUE sample would pass the bound, so the engine makes it a
// sample that keeps the text, which copies nothing (the lead's ruling on
// PR 295; D-238).
TEST(PendingTexts, ViewsCopiedAcrossPointsFillTheArenaExactly) {
    constexpr std::size_t POINTS = 5;
    constexpr std::size_t BOUND = 3;  // min(3, delivery 10, points 5)
    constexpr std::size_t DELIVERY = 10;
    const std::size_t arena = BOUND + (BOUND * SCADA_STRING_MAX);
    PendingTexts texts(room_of(POINTS + DELIVERY, POINTS, arena));
    std::vector<HeldText> held(POINTS);
    std::vector<std::string> old;
    for (std::size_t point = 0; point < POINTS; ++point) {
        old.emplace_back(SCADA_STRING_MAX, static_cast<char>('a' + point));
        held[point].set(old.back());
    }
    texts.delivery_begins();
    std::int64_t time = 0;
    for (std::size_t point = 0; point <= BOUND; ++point) {
        texts.sample_begins(point, NO_TEXT);  // NO_VALUE
        texts.add(point, held[point].write(tag::Quality::BAD, ++time));
        if (point < BOUND) {
            texts.sample_begins(point, 1);  // VALUE "x", one byte
            held[point].set("x");
            texts.add(point, held[point].write(tag::Quality::GOOD, ++time));
        } else {
            texts.sample_begins(point, NO_TEXT);  // past the bound: BAD
            texts.add(point, held[point].write(tag::Quality::BAD, ++time));
        }
    }
    texts.delivery_ends();
    EXPECT_EQ(texts.arena_used(), texts.arena_size());
    EXPECT_EQ(drain(texts), (std::vector<Drained>{{old[0], 1},
                                                  {"x", 2},
                                                  {old[1], 3},
                                                  {"x", 4},
                                                  {old[2], 5},
                                                  {"x", 6},
                                                  {old[3], 7},
                                                  {old[3], 8}}));
}

// NOLINTBEGIN(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers): the mixer's constants and the ranges of the random steps are the test data

// A small random source for the property test below (splitmix64).
class Random {
public:
    explicit Random(std::uint64_t seed) noexcept : state_(seed) {}
    // A number from `low` to `high`, both included.
    std::size_t pick(std::size_t low, std::size_t high) noexcept {
        state_ += 0x9E3779B97F4A7C15ULL;
        std::uint64_t value = state_;
        value = (value ^ (value >> 30U)) * 0xBF58476D1CE4E5B9ULL;
        value = (value ^ (value >> 27U)) * 0x94D049BB133111EBULL;
        value ^= value >> 31U;
        return low + static_cast<std::size_t>(value % (high - low + 1));
    }

private:
    std::uint64_t state_;
};

// One seed's steps, as the engine makes them: writes outside a delivery
// (COMM_FAIL, stale) that keep each point's text, then a delivery with
// repeats whose samples are VALUE samples with new text (within the
// bound, as the engine holds them), VALUE samples that kept the text, and
// samples that are not VALUE. Each point's text is one buffer that only a
// VALUE sample with new text overwrites, as the engine's is.
class RandomSteps {
public:
    static constexpr std::size_t MAX_TEXT = 8;

    explicit RandomSteps(std::size_t seed)
        : random_(seed),
          points_(random_.pick(1, 4)),
          delivery_(random_.pick(1, 12)),
          bound_(random_.pick(1, 3 * MAX_TEXT)),
          texts_(room_of(points_ + delivery_, points_,
                         bound_ + (std::min({bound_, delivery_, points_}) *
                                   SCADA_STRING_MAX))),
          held_(points_) {}

    // One step; the pending writes whose text was not the one given.
    std::size_t step() {
        for (std::size_t point = 0; point < points_; ++point) {
            if (random_.pick(0, 3) == 0) {
                add(point, tag::Quality::BAD);  // outside: keeps the text
            }
        }
        texts_.delivery_begins();
        used_ = 0;
        const std::size_t samples = random_.pick(0, delivery_);
        for (std::size_t sample = 0; sample < samples; ++sample) {
            delivered();
        }
        texts_.delivery_ends();
        copied_ = std::max(copied_, texts_.arena_used());
        std::size_t wrong = 0;
        texts_.drain([&](const PendingText& text) {
            const std::string& expected =
                given_[static_cast<std::size_t>(text.source_time_ns)];
            if (std::string(text.text, text.length) != expected) {
                ++wrong;
            }
            ++written_;
        });
        given_.clear();
        return wrong;
    }

    [[nodiscard]] std::size_t written() const noexcept { return written_; }
    [[nodiscard]] std::size_t copied() const noexcept { return copied_; }

private:
    // The point's write with its text now; its index in `given_` as its
    // source time.
    void add(std::size_t point, tag::Quality quality) {
        given_.emplace_back(held_[point].write(quality, 0).value.text);
        const TagWrite write = held_[point].write(
            quality, static_cast<std::int64_t>(given_.size() - 1));
        texts_.add(point, write);
    }

    // One sample of the delivery, of a random point and kind.
    void delivered() {
        const std::size_t point = random_.pick(0, points_ - 1);
        const std::size_t kind = random_.pick(0, 2);
        std::string text(random_.pick(0, MAX_TEXT), 'a');
        for (char& each : text) {
            each = static_cast<char>('a' + random_.pick(0, 25));
        }
        const std::size_t cost = std::max<std::size_t>(text.size(), 1);
        if (kind == 2 || cost > bound_ - used_) {
            texts_.sample_begins(point, NO_TEXT);  // not VALUE, or past it
            add(point, tag::Quality::BAD);
            return;
        }
        used_ += cost;
        if (kind == 0) {
            texts_.sample_begins(point, text.size());
            held_[point].set(text);
            add(point, tag::Quality::GOOD);
        } else {
            texts_.sample_begins(point, 0);  // a raw value that kept it
            add(point, tag::Quality::BAD);
        }
    }

    Random random_;
    std::size_t points_;
    std::size_t delivery_;
    std::size_t bound_;
    PendingTexts texts_;
    std::vector<HeldText> held_;
    std::vector<std::string> given_;
    std::size_t used_ = 0;
    std::size_t written_ = 0;
    std::size_t copied_ = 0;
};

// Over 100 seeds of 200 steps: every pending write writes exactly the text
// it was given, within pending_capacity and pending_text_bytes (D-238).
TEST(PendingTexts, RandomStepsWriteEveryTextGiven) {
    constexpr std::size_t SEEDS = 100;
    constexpr std::size_t STEPS = 200;
    std::size_t written = 0;
    std::size_t copied = 0;
    for (std::size_t seed = 1; seed <= SEEDS; ++seed) {
        RandomSteps steps(seed);
        std::size_t wrong = 0;
        for (std::size_t step = 0; step < STEPS; ++step) {
            wrong += steps.step();
        }
        EXPECT_EQ(wrong, 0U) << "seed " << seed;
        written += steps.written();
        copied = std::max(copied, steps.copied());
    }
    EXPECT_GT(written, 20'000U);
    EXPECT_GT(copied, 0U);
}

// NOLINTEND(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers)

// A channel of `strings` STRING points and `numbers` others, one device,
// one request of all its points.
CompiledChannel channel_of(std::size_t strings, std::size_t numbers) {
    CompiledChannel channel;
    CompiledDevice& device = channel.devices.emplace_back();
    Request request;
    for (std::size_t index = 0; index < strings + numbers; ++index) {
        CompiledPoint& point = device.points.emplace_back();
        point.rules.tag_type =
            index < strings ? tag::TagType::STRING : tag::TagType::INT64;
        request.points.push_back(static_cast<std::uint32_t>(index));
    }
    device.plan.requests.push_back(std::move(request));
    return channel;
}

// The arena: the largest decoded-text bound, max_frame_bytes by default,
// and 250 bytes for each view a repeat may change, at most one per point,
// per sample and per byte of the bound (D-238).
TEST(PendingTexts, TheArenaIsTheBoundAndTheChangedViews) {
    const CompiledChannel channel = channel_of(3, 2);  // a delivery of 5
    const std::array<DeviceCaps, 1> framed{DeviceCaps{.max_frame_bytes = 134}};
    EXPECT_EQ(pending_text_bytes(channel, framed),
              134U + (3U * SCADA_STRING_MAX));
    const std::array<DeviceCaps, 1> declared{
        DeviceCaps{.max_frame_bytes = 134, .max_decoded_text_bytes = 2}};
    EXPECT_EQ(pending_text_bytes(channel, declared),
              2U + (2U * SCADA_STRING_MAX));
    EXPECT_EQ(pending_text_bytes(channel_of(0, 4), framed), 0U);
    const PendingRoom room = pending_room(channel, framed, 5);
    EXPECT_EQ(room.texts.capacity(), 3U + 5U);
    EXPECT_EQ(room.bytes.size(), 134U + (3U * SCADA_STRING_MAX));
    EXPECT_EQ(room.last.size(), 5U);
}

}  // namespace
}  // namespace scada::driver::detail
