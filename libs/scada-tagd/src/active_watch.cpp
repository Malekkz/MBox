#include "active_watch.h"

#include "scada/common/fd.h"
#include "scada/common/result.h"
#include "scada/common/status.h"

#include <fcntl.h>
#include <string.h>  // NOLINT(modernize-deprecated-headers): strnlen is POSIX, declared here
#include <sys/inotify.h>
#include <sys/types.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <new>
#include <span>
#include <string>
#include <string_view>
#include <utility>

namespace scada::tagd {

namespace {

// The link the store renames into place (configuration schemas 13.5).
constexpr std::string_view ACTIVE = "active";

// IN_CREATE as well as IN_MOVED_TO: a store written by hand, or a link
// made in place, is seen too. IN_MOVE_SELF and IN_DELETE_SELF: the
// directory itself moved or went, so the watch no longer names the
// store's path.
constexpr std::uint32_t MASK =
    IN_MOVED_TO | IN_CREATE | IN_MOVE_SELF | IN_DELETE_SELF | IN_ONLYDIR;

// The events after which the watch is set up again on the store's path.
constexpr std::uint32_t GONE = IN_IGNORED | IN_MOVE_SELF | IN_DELETE_SELF;

// An event's fixed part, as the kernel lays it out (inotify_event without
// its flexible name, which a bit_cast cannot take).
struct EventHeader {
    std::int32_t wd;
    std::uint32_t mask;
    std::uint32_t cookie;
    std::uint32_t len;
};
static_assert(sizeof(EventHeader) == sizeof(inotify_event));

// The fixed part of the event at the front of `bytes`, which holds at
// least sizeof(EventHeader) bytes.
EventHeader header_of(std::span<const char> bytes) noexcept {
    std::array<char, sizeof(EventHeader)> raw{};
    std::copy_n(bytes.begin(), raw.size(), raw.begin());
    return std::bit_cast<EventHeader>(raw);
}

// Room for many events at once; one read takes whole events only.
constexpr std::size_t BUFFER_BYTES = 4096;

// The path through which a descriptor opened with O_PATH is watched:
// inotify_add_watch takes a path, and this one names the directory opened,
// not whatever the store's path names now.
std::string descriptor_path(int descriptor) {
    return "/proc/self/fd/" + std::to_string(descriptor);
}

// The directory `store_dir`, opened to be named only (O_PATH).
Fd open_directory(const std::string& store_dir) noexcept {
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): open has no other form
    return Fd(::open(store_dir.c_str(), O_PATH | O_DIRECTORY | O_CLOEXEC));
}

// The watch of the directory `store_dir` on `inotify`, or -1. The
// directory is opened once (O_PATH) and watched through that descriptor,
// which is then closed: the watch stays on the directory opened, and an
// open descriptor would keep a removed directory alive, so that its
// removal would never be reported.
int watch_of(int inotify, const std::string& store_dir) noexcept {
    const Fd directory = open_directory(store_dir);
    if (!directory.valid()) {
        return -1;
    }
    try {
        return ::inotify_add_watch(
            inotify, descriptor_path(directory.get()).c_str(), MASK);
    } catch (const std::bad_alloc&) {
        return -1;
    }
}

// Whether `event`, its name in `name`, makes a look: `active` created or
// renamed into place, or events lost.
bool is_look(const EventHeader& event, std::span<const char> name) noexcept {
    if ((event.mask & IN_Q_OVERFLOW) != 0) {
        return true;
    }
    if ((event.mask & (IN_MOVED_TO | IN_CREATE)) == 0 || name.empty()) {
        return false;
    }
    // The name is padded with NULs to its length.
    const std::string_view text(name.data(),
                                ::strnlen(name.data(), name.size()));
    return text == ACTIVE;
}

}  // namespace

Result<ActiveWatch> ActiveWatch::open(const std::string& store_dir) {
    Fd inotify(::inotify_init1(IN_NONBLOCK | IN_CLOEXEC));
    if (!inotify.valid()) {
        return Status{StatusCode::UNAVAILABLE, "inotify_init1 failed"};
    }
    const int watch = watch_of(inotify.get(), store_dir);
    if (watch < 0) {
        return Status{StatusCode::UNAVAILABLE,
                      "the store directory cannot be opened or watched"};
    }
    return ActiveWatch(store_dir, std::move(inotify), watch);
}

bool ActiveWatch::arm() noexcept {
    if (watch_ >= 0) {
        (void)::inotify_rm_watch(inotify_.get(), watch_);
        watch_ = -1;
    }
    watch_ = watch_of(inotify_.get(), store_dir_);
    return watch_ >= 0;
}

bool ActiveWatch::read_events(Taken& taken) noexcept {
    bool rearm = false;
    std::array<char, BUFFER_BYTES> buffer{};
    for (;;) {
        const ssize_t got =
            ::read(inotify_.get(), buffer.data(), buffer.size());
        if (got <= 0) {
            return rearm;  // EAGAIN: drained; another error: the 5 s look
                           // serves
        }
        const std::span<const char> bytes(buffer.data(),
                                          static_cast<std::size_t>(got));
        std::size_t offset = 0;
        while (offset + sizeof(EventHeader) <= bytes.size()) {
            const EventHeader event = header_of(bytes.subspan(offset));
            const std::size_t name_at = offset + sizeof(EventHeader);
            if (name_at + event.len > bytes.size()) {
                break;  // never split by the kernel; dropped if it were
            }
            ++taken.events;
            taken.look =
                taken.look || is_look(event, bytes.subspan(name_at, event.len));
            // Only the watch in use: the removal of an earlier one (by
            // `arm`) queues its own IN_IGNORED, which must not start
            // another round.
            rearm = rearm || ((event.mask & GONE) != 0 && event.wd == watch_);
            // An overflow may have swallowed an IN_IGNORED: set up again.
            rearm = rearm || (event.mask & IN_Q_OVERFLOW) != 0;
            offset = name_at + event.len;
        }
    }
}

ActiveWatch::Taken ActiveWatch::take() noexcept {
    Taken taken;
    if (!inotify_.valid()) {
        return taken;
    }
    if (read_events(taken)) {
        // What changed while the directory was not watched was not seen.
        taken.look = true;
        if (!arm()) {
            inotify_.reset();
        }
    }
    return taken;
}

}  // namespace scada::tagd
