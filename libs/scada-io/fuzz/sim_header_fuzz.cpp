// The check of the simulator state's header over any bytes (driver
// interface contract 14; #107, D-307): another process writes the file, so
// its header is outside input. The check never crashes, and a header it
// accepts gives counts within bounds whose parts fit exactly in the file.

#include "scada/io/sim_state.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <span>

namespace {

using scada::io::sim::SimHeader;

void require(bool condition) {
    if (!condition) {
        std::abort();
    }
}

}  // namespace

// The input is a header's bytes, then the file's size (8 bytes); short
// input is padded with zeros.
// NOLINTNEXTLINE(readability-identifier-naming): the name is set by libFuzzer
extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data,
                                      std::size_t size) {
    const std::span<const std::uint8_t> input(data, size);
    std::array<std::uint8_t, sizeof(SimHeader)> header_bytes{};
    std::array<std::uint8_t, sizeof(std::uint64_t)> size_bytes{};
    const std::size_t header_part = std::min(input.size(), header_bytes.size());
    std::ranges::copy(input.first(header_part), header_bytes.begin());
    const std::span<const std::uint8_t> rest = input.subspan(header_part);
    std::ranges::copy(rest.first(std::min(rest.size(), size_bytes.size())),
                      size_bytes.begin());

    const auto header = std::bit_cast<SimHeader>(header_bytes);
    const auto file_size = std::bit_cast<std::uint64_t>(size_bytes);
    if (!scada::io::sim::check_sim_header(header, file_size).ok()) {
        return 0;
    }
    const scada::io::sim::SimCounts counts{.channels = header.channel_count,
                                           .lines = header.line_count,
                                           .ring_slots = header.ring_slots};
    require(header.magic == scada::io::sim::SIM_MAGIC);
    require(counts.channels >= 1 &&
            counts.channels <= scada::io::sim::SIM_MAX_CHANNELS);
    require(counts.lines >= 1 && counts.lines <= scada::io::sim::SIM_MAX_LINES);
    require(counts.ring_slots >= 1 &&
            counts.ring_slots <= scada::io::sim::SIM_MAX_RING_SLOTS);
    require(file_size == scada::io::sim::sim_size(counts));
    require(scada::io::sim::sim_lines_offset(counts) <
            scada::io::sim::sim_rings_offset(counts));
    require(scada::io::sim::sim_rings_offset(counts) < file_size);
    return 0;
}
