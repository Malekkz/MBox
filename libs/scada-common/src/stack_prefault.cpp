#include "scada/common/stack_prefault.h"

#include <array>
#include <cstddef>

namespace scada {

namespace {

// The stack one call of `touch_frames` takes: at least one page of either
// architecture, so that every page of the stack is written.
constexpr std::size_t FRAME_BYTES = 4096;

// Writes one frame of `FRAME_BYTES`, then the next below it, until
// `remaining` is spent. Each byte is written by a volatile store of its
// own: a value-initialised volatile array alone is not enough, since GCC
// at -O2 drops its initialisation and folds three levels of the recursion
// into one frame (the release build of PR 487). The inner call goes through
// a volatile function pointer, so that no compiler inlines or folds it, and
// the last write follows it, so that it is no tail call reusing this frame.
// NOLINTNEXTLINE(misc-no-recursion): bounded by `remaining` / FRAME_BYTES
void touch_frames(std::size_t remaining) noexcept {
    std::array<volatile unsigned char, FRAME_BYTES> frame{};
    for (volatile unsigned char& byte : frame) {
        byte = 0;
    }
    if (remaining > FRAME_BYTES) {
        void (*volatile const next)(std::size_t) noexcept = &touch_frames;
        next(remaining - FRAME_BYTES);
    }
    frame.back() = 0;
}

}  // namespace

void prefault_stack(std::size_t bytes) noexcept {
    if (bytes > 0) {
        touch_frames(bytes);
    }
}

}  // namespace scada
