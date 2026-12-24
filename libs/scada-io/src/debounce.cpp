#include "scada/io/debounce.h"

#include "scada/common/realtime.h"

#include <cstdint>

namespace scada::io {

SCADA_RT bool LineDebounce::apply(bool raw, std::int64_t now_ns) noexcept {
    if (!started_ || period_ns_ == 0) {
        started_ = true;
        stable_ = raw;
        pending_ = false;
        return stable_;
    }
    if (raw == stable_) {
        pending_ = false;  // a bounce back cancels the change
        return stable_;
    }
    if (!pending_) {
        // Measured from the first sample at the other level: the level is
        // known to have held from then (D-350, the committee's Q1).
        pending_ = true;
        pending_since_ns_ = now_ns;
        return stable_;
    }
    if (now_ns >= pending_since_ns_ &&
        now_ns - pending_since_ns_ >= period_ns_) {
        stable_ = raw;
        pending_ = false;
    }
    return stable_;
}

SCADA_RT void LineDebounce::reset() noexcept {
    started_ = false;
    pending_ = false;
}

}  // namespace scada::io
