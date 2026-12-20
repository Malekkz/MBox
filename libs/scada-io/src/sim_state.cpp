// The one source file of `libscada-io` with raw access to mapped memory
// (section 9 of the coding standard; D-307, D-309): the simulator's shared
// state.

#include "scada/io/sim_state.h"

#include "scada/common/shared_memory.h"
#include "scada/common/status.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>

namespace scada::io::sim {

static_assert(IS_SHARED_STRUCT<SimHeader>);
static_assert(IS_SHARED_STRUCT<SimChannel>);
static_assert(IS_SHARED_STRUCT<SimLine>);
static_assert(IS_SHARED_STRUCT<SimReport>);
static_assert(IS_SHARED_ATOMIC<std::uint32_t>);
static_assert(IS_SHARED_ATOMIC<std::uint64_t>);
static_assert(IS_SHARED_ATOMIC<std::int64_t>);

// A size, alignment or offset and the value the layout fixes for it.
struct LayoutCheck {
    std::size_t actual;
    std::size_t expected;
};

constexpr bool all_hold(std::span<const LayoutCheck> checks) noexcept {
    return std::ranges::all_of(checks, [](const LayoutCheck& check) {
        return check.actual == check.expected;
    });
}

constexpr std::array HEADER_CHECKS{
    LayoutCheck{sizeof(SimHeader), 40},
    LayoutCheck{alignof(SimHeader), 8},
    LayoutCheck{offsetof(SimHeader, magic), 0},
    LayoutCheck{offsetof(SimHeader, size), 8},
    LayoutCheck{offsetof(SimHeader, layout_version), 16},
    LayoutCheck{offsetof(SimHeader, owner_uid), 20},
    LayoutCheck{offsetof(SimHeader, channel_count), 24},
    LayoutCheck{offsetof(SimHeader, line_count), 28},
    LayoutCheck{offsetof(SimHeader, ring_slots), 32},
    LayoutCheck{offsetof(SimHeader, reserved), 36},
};
static_assert(all_hold(HEADER_CHECKS));

constexpr std::array CHANNEL_CHECKS{
    LayoutCheck{sizeof(SimChannel), 80},
    LayoutCheck{alignof(SimChannel), 8},
    LayoutCheck{offsetof(SimChannel, name), 0},
    LayoutCheck{offsetof(SimChannel, first_line), 32},
    LayoutCheck{offsetof(SimChannel, line_count), 36},
    LayoutCheck{offsetof(SimChannel, open_fault), 40},
    LayoutCheck{offsetof(SimChannel, calls_failed), 44},
    LayoutCheck{offsetof(SimChannel, delay_ms), 48},
    LayoutCheck{offsetof(SimChannel, reserved), 60},
    LayoutCheck{offsetof(SimChannel, written), 64},
    LayoutCheck{offsetof(SimChannel, dropped), 72},
};
static_assert(all_hold(CHANNEL_CHECKS));

constexpr std::array LINE_CHECKS{
    LayoutCheck{sizeof(SimLine), 56},
    LayoutCheck{alignof(SimLine), 8},
    LayoutCheck{offsetof(SimLine, key), 0},
    LayoutCheck{offsetof(SimLine, input_bits), 32},
    LayoutCheck{offsetof(SimLine, input_set), 40},
    LayoutCheck{offsetof(SimLine, write_mode), 44},
    LayoutCheck{offsetof(SimLine, level), 48},
    LayoutCheck{offsetof(SimLine, level_set), 52},
};
static_assert(all_hold(LINE_CHECKS));

constexpr std::array REPORT_CHECKS{
    LayoutCheck{sizeof(SimReport), 32},
    LayoutCheck{alignof(SimReport), 8},
    LayoutCheck{offsetof(SimReport, time_ns), 0},
    LayoutCheck{offsetof(SimReport, line), 8},
    LayoutCheck{offsetof(SimReport, call), 12},
    LayoutCheck{offsetof(SimReport, value), 16},
    LayoutCheck{offsetof(SimReport, reserved), 20},
    LayoutCheck{offsetof(SimReport, seq), 24},
};
static_assert(all_hold(REPORT_CHECKS));

namespace {

bool counts_in_bounds(const SimCounts& counts) noexcept {
    return counts.channels >= 1 && counts.channels <= SIM_MAX_CHANNELS &&
           counts.lines >= 1 && counts.lines <= SIM_MAX_LINES &&
           counts.ring_slots >= 1 && counts.ring_slots <= SIM_MAX_RING_SLOTS;
}

}  // namespace

// With the bounds above the largest file is under 600 MiB, so none of the
// sums below can wrap.
std::uint64_t sim_channels_offset() noexcept {
    return sizeof(SimHeader);
}

std::uint64_t sim_lines_offset(const SimCounts& counts) noexcept {
    return sim_channels_offset() +
           (std::uint64_t{counts.channels} * sizeof(SimChannel));
}

std::uint64_t sim_rings_offset(const SimCounts& counts) noexcept {
    return sim_lines_offset(counts) +
           (std::uint64_t{counts.lines} * sizeof(SimLine));
}

std::uint64_t sim_size(const SimCounts& counts) noexcept {
    if (!counts_in_bounds(counts)) {
        return 0;
    }
    const std::uint64_t slots =
        std::uint64_t{counts.channels} * counts.ring_slots;
    return sim_rings_offset(counts) + (slots * sizeof(SimReport));
}

Status check_sim_header(const SimHeader& header,
                        std::uint64_t file_size) noexcept {
    if (header.magic != SIM_MAGIC) {
        return {StatusCode::INVALID_ARGUMENT, "magic"};
    }
    if (header.layout_version != SIM_LAYOUT_VERSION) {
        return {StatusCode::INVALID_ARGUMENT, "layout version"};
    }
    const SimCounts counts{.channels = header.channel_count,
                           .lines = header.line_count,
                           .ring_slots = header.ring_slots};
    if (!counts_in_bounds(counts)) {
        return {StatusCode::INVALID_ARGUMENT, "counts"};
    }
    if (header.size != sim_size(counts)) {
        return {StatusCode::INVALID_ARGUMENT, "size"};
    }
    if (header.size != file_size) {
        return {StatusCode::INVALID_ARGUMENT, "file size"};
    }
    if (header.reserved != 0) {
        return {StatusCode::INVALID_ARGUMENT, "reserved"};
    }
    return {};
}

bool valid_sim_text(const SimText& text) noexcept {
    const auto* const end = std::ranges::find(text, '\0');
    const std::span<const char> used(text.begin(), end);
    const std::span<const char> rest(end, text.end());
    const auto printable = [](char each) { return each >= '!' && each <= '~'; };
    // 1 to 31 bytes: a NUL must end them within the field
    return !used.empty() && !rest.empty() &&
           std::ranges::all_of(used, printable) &&
           std::ranges::all_of(rest, [](char each) { return each == '\0'; });
}

}  // namespace scada::io::sim
