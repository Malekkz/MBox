#include "scada/common/stack_prefault.h"

#include <array>
#include <cstddef>

namespace scada {

namespace {

// The stack one call of `touch_frames` takes, and the distance between two
// of its writes: below the smallest page size of either architecture, so
// that every page of the frame is written.
constexpr std::size_t FRAME_BYTES = 4096;
constexpr std::size_t TOUCH_STRIDE = 512;

// Writes one frame of `FRAME_BYTES`, then the next below it, until
// `remaining` is spent. The writes are volatile, so neither the frame nor
// the call is optimised away; the last write follows the inner call, so the
// call is no tail call that would reuse this frame.
// NOLINTNEXTLINE(misc-no-recursion): bounded by `remaining` / FRAME_BYTES
void touch_frames(std::size_t remaining) noexcept {
    std::array<volatile unsigned char, FRAME_BYTES> frame;
    for (std::size_t offset = 0; offset < FRAME_BYTES; offset += TOUCH_STRIDE) {
        frame[offset] = 0;
    }
    if (remaining > FRAME_BYTES) {
        touch_frames(remaining - FRAME_BYTES);
    }
    frame[FRAME_BYTES - 1] = 0;
}

}  // namespace

void prefault_stack(std::size_t bytes) noexcept {
    if (bytes > 0) {
        touch_frames(bytes);
    }
}

}  // namespace scada
