#ifndef SCADA_TAGD_ACTIVE_WATCH_H
#define SCADA_TAGD_ACTIVE_WATCH_H

// The watch of the version store's `active` link (configuration schemas
// 13.5; decision D-227): an inotify watch on the store directory, so that
// a rename of `active` is looked at in the next round of the main loop.
// The look at the link every 5 s stays, so that a missed event delays a
// change but cannot lose it. A copy of libscada-driver's (D-222): the code
// cannot be shared across the two libraries yet (D-227). Main thread only;
// not real-time.

#include <cstdint>
#include <string>
#include <utility>

#include "scada/common/fd.h"
#include "scada/common/result.h"

namespace scada::tagd {

class ActiveWatch {
public:
    // What one `take` found.
    struct Taken {
        // `active` was created or renamed into place, the queue overflowed,
        // or the watch was set up again: the caller looks at `active` once.
        bool look = false;
        // The events read, of every kind (for the tests).
        std::uint32_t events = 0;
    };

    // Watches nothing; `fd()` is -1.
    ActiveWatch() noexcept = default;

    // Watches the directory `store_dir`. The directory is opened once
    // (O_PATH) and watched through that descriptor, so that the watch
    // stays on the directory opened, never a path resolved again at each
    // event. An error if the directory cannot be opened or watched.
    [[nodiscard]] static Result<ActiveWatch> open(const std::string& store_dir);

    // The descriptor to poll for input, or -1 when nothing is watched.
    [[nodiscard]] int fd() const noexcept { return inotify_.get(); }

    // Reads every queued event without blocking. A burst of renames is one
    // look. When the directory was removed (IN_DELETE_SELF), moved
    // (IN_MOVE_SELF) or unmounted (IN_IGNORED), or the queue overflowed
    // (which may have swallowed one of those), the watch is set up
    // again on `store_dir`, and that counts as a look too: what changed
    // meanwhile was not seen. If setting it up again fails, `fd()` is -1
    // from then on: the caller's 5 s look finds the changes and opens a new
    // watch (ActiveFollower, D-227).
    [[nodiscard]] Taken take() noexcept;

private:
    ActiveWatch(std::string store_dir, Fd inotify, int watch) noexcept
        : store_dir_(std::move(store_dir)),
          inotify_(std::move(inotify)),
          watch_(watch) {}

    // Opens `store_dir_` again and watches it; false on failure.
    bool arm() noexcept;
    // Reads every queued event into `taken`; true when the watch must be
    // set up again.
    bool read_events(Taken& taken) noexcept;

    std::string store_dir_;
    Fd inotify_;
    int watch_ = -1;
};

}  // namespace scada::tagd

#endif  // SCADA_TAGD_ACTIVE_WATCH_H
