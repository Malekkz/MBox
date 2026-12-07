#ifndef SCADA_TAG_INTERRUPTED_H
#define SCADA_TAG_INTERRUPTED_H

// A bounded retry of a system call that a signal interrupted (EINTR), for
// the calls of libscada-tag outside real-time code (decision D-249, #316).
// Private to libscada-tag.

#include <cerrno>

namespace scada::tag {

// How often a call is made in all when a signal keeps interrupting it.
inline constexpr int INTERRUPTED_ATTEMPTS = 16;

// Calls `call_once` (returning 0, or an error number) again after EINTR, at
// most INTERRUPTED_ATTEMPTS times, and returns its last result: a storm of
// signals cannot keep the caller looping. Any other result ends the
// retries at once. The caller treats a final EINTR as the error it is.
template <typename CallOnce>
[[nodiscard]] int retry_interrupted(CallOnce call_once) noexcept {
    int error = call_once();
    for (int attempt = 1; attempt < INTERRUPTED_ATTEMPTS && error == EINTR;
         ++attempt) {
        error = call_once();
    }
    return error;
}

}  // namespace scada::tag

#endif  // SCADA_TAG_INTERRUPTED_H
