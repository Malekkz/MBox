// The simulator state's layout and header check (driver interface contract
// 14; #107, D-307): each field the check reads, each way it refuses.

#include "scada/common/status.h"
#include "scada/io/sim_state.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string_view>

namespace scada::io::sim {
namespace {

constexpr std::uint32_t OWNER_UID = 1000;
constexpr SimCounts TYPICAL{.channels = 4, .lines = 8, .ring_slots = 16};

SimHeader header_for(const SimCounts& counts) {
    return SimHeader{.magic = SIM_MAGIC,
                     .size = sim_size(counts),
                     .layout_version = SIM_LAYOUT_VERSION,
                     .owner_uid = OWNER_UID,
                     .channel_count = counts.channels,
                     .line_count = counts.lines,
                     .ring_slots = counts.ring_slots,
                     .reserved = 0};
}

SimText text(std::string_view value) {
    SimText out{};
    std::ranges::copy(value.substr(0, out.size()), out.begin());
    return out;
}

TEST(IoSimLayout, TheSizeIsTheSumOfTheParts) {
    // 40 + 4 * 80 + 8 * 56 + 4 * 16 * 32
    EXPECT_EQ(sim_size(TYPICAL), 2856U);
    EXPECT_EQ(sim_channels_offset(), 40U);
    EXPECT_EQ(sim_lines_offset(TYPICAL), 360U);
    EXPECT_EQ(sim_rings_offset(TYPICAL), 808U);
}

TEST(IoSimLayout, CountsOutOfBoundsHaveNoSize) {
    EXPECT_EQ(sim_size({.channels = 0, .lines = 1, .ring_slots = 1}), 0U);
    EXPECT_EQ(sim_size({.channels = 1, .lines = 0, .ring_slots = 1}), 0U);
    EXPECT_EQ(sim_size({.channels = 1, .lines = 1, .ring_slots = 0}), 0U);
    EXPECT_EQ(
        sim_size(
            {.channels = SIM_MAX_CHANNELS + 1, .lines = 1, .ring_slots = 1}),
        0U);
    EXPECT_EQ(
        sim_size({.channels = 1, .lines = SIM_MAX_LINES + 1, .ring_slots = 1}),
        0U);
    EXPECT_EQ(
        sim_size(
            {.channels = 1, .lines = 1, .ring_slots = SIM_MAX_RING_SLOTS + 1}),
        0U);
    EXPECT_NE(sim_size({.channels = SIM_MAX_CHANNELS,
                        .lines = SIM_MAX_LINES,
                        .ring_slots = SIM_MAX_RING_SLOTS}),
              0U);
}

TEST(IoSimLayout, AGoodHeaderIsTaken) {
    EXPECT_TRUE(check_sim_header(header_for(TYPICAL), sim_size(TYPICAL)).ok());
}

TEST(IoSimLayout, EachWrongFieldIsNamed) {
    const auto refused = [](const SimHeader& header, std::uint64_t file_size,
                            std::string_view field) {
        const Status status = check_sim_header(header, file_size);
        EXPECT_EQ(status.code(), StatusCode::INVALID_ARGUMENT) << field;
        EXPECT_EQ(status.message(), field);
    };
    const std::uint64_t size = sim_size(TYPICAL);

    SimHeader header = header_for(TYPICAL);
    header.magic ^= 1U;
    refused(header, size, "magic");

    header = header_for(TYPICAL);
    header.layout_version = SIM_LAYOUT_VERSION + 1;
    refused(header, size, "layout version");

    header = header_for(TYPICAL);
    header.channel_count = 0;
    refused(header, size, "counts");

    header = header_for(TYPICAL);
    header.ring_slots = SIM_MAX_RING_SLOTS + 1;
    refused(header, size, "counts");

    header = header_for(TYPICAL);
    header.line_count += 1;  // a size made for other counts
    refused(header, size, "size");

    refused(header_for(TYPICAL), size + 1, "file size");
    refused(header_for(TYPICAL), size - 1, "file size");

    header = header_for(TYPICAL);
    header.reserved = 1;
    refused(header, size, "reserved");
}

TEST(IoSimLayout, TextIsOneTo31PrintableBytes) {
    EXPECT_TRUE(valid_sim_text(text("a")));
    EXPECT_TRUE(valid_sim_text(text("in-1/~!")));
    EXPECT_TRUE(valid_sim_text(text(
        std::string_view("abcdefghijklmnopqrstuvwxyz01234"))));  // 31 bytes

    EXPECT_FALSE(valid_sim_text(text("")));
    EXPECT_FALSE(valid_sim_text(text("a b")));
    EXPECT_FALSE(valid_sim_text(text("tab\there")));
    SimText full{};
    full.fill('a');  // 32 bytes: no NUL ends it
    EXPECT_FALSE(valid_sim_text(full));
    SimText after = text("ab");
    constexpr std::size_t PAST_THE_NUL = 5;
    after.at(PAST_THE_NUL) = 'x';  // a byte after the NUL that ends it
    EXPECT_FALSE(valid_sim_text(after));
    SimText high = text("ab");
    constexpr unsigned char NOT_ASCII = 0x80;
    high.at(1) = static_cast<char>(NOT_ASCII);
    EXPECT_FALSE(valid_sim_text(high));
}

}  // namespace
}  // namespace scada::io::sim
