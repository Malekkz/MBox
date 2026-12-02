#ifndef SCADA_CONFSTORE_LOCK_H
#define SCADA_CONFSTORE_LOCK_H

// The store lock (configuration schemas contract 13.2, "one command at a
// time"): `scadactl config` and `scada-conf --recover` hold an exclusive
// `flock` on `lock` from staging to the end of the observation of the
// apply. Another command waits a bounded time, then fails with a message
// that names the holder. Decision D-195.

#include "scada/common/fd.h"
#include "scada/common/result.h"
#include "scada/confstore/store.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace scada::confstore {

// How long a command waits for the lock unless told otherwise (13.2). A
// holder keeps the lock from staging to the end of its observation, which
// can be longer; a command that still finds it held then fails and names
// the holder.
inline constexpr std::chrono::milliseconds DEFAULT_LOCK_WAIT{60'000};

// The longest command text a holder records.
inline constexpr std::size_t MAX_LOCK_COMMAND_BYTES = 128;

// Who holds the lock, as the holder wrote it into `lock` once it held it.
// Information for a message only: the `flock` alone decides who holds the
// store.
struct LockHolder {
    std::int64_t pid = 0;
    // For example `scadactl config commit` or `scada-conf --recover`.
    std::string command;
};

// The lock, held until it is destroyed. Moves; does not copy.
class StoreLock {
public:
    // Takes the lock of `store`, creating `lock` if it is not there, and
    // records this process's pid and `command` in it. `lock` must be a
    // regular file owned by the effective uid (FAILED_PRECONDITION
    // otherwise), checked on the opened file before the lock is taken, and
    // is set to mode 0600, so that no service can take it and block a
    // commit. Waits at most `wait` while another holds it, then gives
    // TIMEOUT; the caller then names the holder with `read_lock_holder`.
    // INVALID_ARGUMENT for a `command` that is empty, over
    // MAX_LOCK_COMMAND_BYTES or not free text.
    //
    // The lock belongs to the open file, not the process: a second
    // `acquire` in the same process waits as another process would, and a
    // child started with `exec` does not inherit it. The kernel releases it
    // when its holder ends, however it ends, so it never goes stale. A child
    // made by `fork` shares the open file: it must leave by `_exit` (or
    // `exec`) and never destroy the parent's StoreLock, whose destructor
    // would clear the holder's record.
    [[nodiscard]] static Result<StoreLock> acquire(
        const Store& store, std::string_view command,
        std::chrono::milliseconds wait = DEFAULT_LOCK_WAIT);

    StoreLock(StoreLock&&) noexcept = default;
    StoreLock& operator=(StoreLock&&) noexcept = default;
    StoreLock(const StoreLock&) = delete;
    StoreLock& operator=(const StoreLock&) = delete;
    // Clears the holder's record, then releases the lock.
    ~StoreLock();

    // The open lock file, so that a writer can check that this lock is the
    // one of the store it writes (the same file as the store's `lock`).
    [[nodiscard]] int descriptor() const noexcept { return file_.get(); }

private:
    explicit StoreLock(Fd file) noexcept : file_(std::move(file)) {}

    Fd file_;
};

// OK if `lock` is `store`'s: its open file is the store's `lock` (the same
// device and inode), so that a caller cannot work on one store under the
// lock of another. FAILED_PRECONDITION "the lock held is not this store's"
// otherwise; IO_ERROR if either cannot be read.
[[nodiscard]] Status check_held(const Store& store, const StoreLock& lock);

// The holder `lock` records. NOT_FOUND if it records none (no holder yet,
// or the last one released it); DATA_CORRUPT if the record is not in its
// format. A message only: by the time it is read, the holder may be gone.
[[nodiscard]] Result<LockHolder> read_lock_holder(const Store& store);

// The holder in the text of `lock`, as `read_lock_holder` reads it: NOT_FOUND
// for an empty text, DATA_CORRUPT for one outside its format, UNSUPPORTED
// for another format version, OUT_OF_RANGE over 4 KiB. A fuzz target.
[[nodiscard]] Result<LockHolder> parse_lock_holder(std::string_view text);

}  // namespace scada::confstore

#endif  // SCADA_CONFSTORE_LOCK_H
