#include "scada/confstore/lock.h"

#include "codec.h"
#include "scada/common/clock.h"
#include "scada/common/fd.h"
#include "scada/common/json_strings.h"
#include "scada/common/result.h"
#include "scada/common/status.h"
#include "scada/confstore/layout.h"
#include "scada/confstore/store.h"

#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>  // NOLINT(modernize-deprecated-headers): clock_nanosleep is declared here, not in <ctime>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <new>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>

namespace scada::confstore {

namespace {

constexpr std::string_view LOCK_KIND = "scada-conf-lock";
// How often a waiting command tries the lock again.
constexpr std::int64_t RETRY_NS = 10'000'000;
// The holder's record is a few dozen bytes.
constexpr std::size_t MAX_LOCK_FILE_BYTES = 4096;
constexpr mode_t LOCK_MODE = 0600;
constexpr mode_t ALL_PERMISSIONS = 07777;
constexpr std::int64_t NS_PER_MS = 1'000'000;

void pause_ns(std::int64_t nanoseconds) noexcept {
    timespec pause{};
    pause.tv_sec = nanoseconds / NANOSECONDS_PER_SECOND;
    pause.tv_nsec = nanoseconds % NANOSECONDS_PER_SECOND;
    static_cast<void>(::clock_nanosleep(CLOCK_MONOTONIC, 0, &pause, nullptr));
}

// Writes the holder's record over the file's content.
Status write_holder(int file, std::string_view command) {
    json::Writer writer;
    writer.begin_object();
    detail::write_header(writer, LOCK_KIND);
    detail::write_field(writer, "pid", std::to_string(::getpid()));
    detail::write_field(writer, "command", command);
    writer.end_object();
    const Result<std::string> text = writer.finish();
    if (!text.ok()) {
        return detail::BAD_RECORD;
    }
    if (::ftruncate(file, 0) != 0) {
        return {StatusCode::IO_ERROR, "the lock file cannot be written"};
    }
    const std::span<const char> whole(text.value());
    std::size_t done = 0;
    while (done < whole.size()) {
        const std::span<const char> rest = whole.subspan(done);
        const ssize_t wrote =
            ::pwrite(file, rest.data(), rest.size(), static_cast<off_t>(done));
        if (wrote < 0 && errno == EINTR) {
            continue;
        }
        if (wrote <= 0) {
            return {StatusCode::IO_ERROR, "the lock file cannot be written"};
        }
        done += static_cast<std::size_t>(wrote);
    }
    return {};
}

}  // namespace

Result<StoreLock> StoreLock::acquire(const Store& store,
                                     std::string_view command,
                                     std::chrono::milliseconds wait) {
    if (command.empty() ||
        !detail::is_free_text(command, MAX_LOCK_COMMAND_BYTES) ||
        wait.count() < 0) {
        return Status(StatusCode::INVALID_ARGUMENT,
                      "a lock command must be free text of 1 to 128 bytes");
    }
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): openat has no other form
    Fd file(::openat(store.descriptor(), std::string(LOCK_FILE).c_str(),
                     O_RDWR | O_CREAT | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC,
                     LOCK_MODE));
    if (!file.valid()) {
        if (errno == ELOOP || errno == EISDIR) {
            return Status(StatusCode::FAILED_PRECONDITION,
                          "the lock file is not a regular file");
        }
        return Status(errno == EACCES ? StatusCode::PERMISSION_DENIED
                                      : StatusCode::IO_ERROR,
                      "the lock file cannot be opened");
    }
    // Checked on the opened file, so that nothing can swap it in between:
    // a lock file of another owner could be held by that owner to block
    // every commit.
    struct stat info {};
    if (::fstat(file.get(), &info) != 0 || !S_ISREG(info.st_mode)) {
        return Status(StatusCode::FAILED_PRECONDITION,
                      "the lock file is not a regular file");
    }
    if (info.st_uid != ::geteuid()) {
        return Status(StatusCode::FAILED_PRECONDITION,
                      "the lock file belongs to another user");
    }
    if ((info.st_mode & ALL_PERMISSIONS) != LOCK_MODE &&
        ::fchmod(file.get(), LOCK_MODE) != 0) {
        return Status(StatusCode::IO_ERROR,
                      "the lock file's mode cannot be set");
    }
    const std::int64_t max_ms =
        std::numeric_limits<std::int64_t>::max() / NS_PER_MS / 2;
    const std::int64_t wait_ns =
        std::min<std::int64_t>(wait.count(), max_ms) * NS_PER_MS;
    const std::int64_t deadline = monotonic_ns() + wait_ns;
    while (::flock(file.get(), LOCK_EX | LOCK_NB) != 0) {
        if (errno == EINTR) {
            continue;
        }
        if (errno != EWOULDBLOCK) {
            return Status(StatusCode::IO_ERROR, "the store cannot be locked");
        }
        const std::int64_t left = deadline - monotonic_ns();
        if (left <= 0) {
            return Status(StatusCode::TIMEOUT,
                          "another command holds the version store");
        }
        pause_ns(std::min(left, RETRY_NS));
    }
    try {
        if (const Status written = write_holder(file.get(), command);
            !written.ok()) {
            return written;
        }
    } catch (const std::bad_alloc&) {
        return Status(StatusCode::RESOURCE_EXHAUSTED,
                      "no memory to record the lock holder");
    }
    return StoreLock(std::move(file));
}

StoreLock::~StoreLock() {
    if (file_.valid()) {
        // An empty record says "no holder" to a command that reads it
        // before the next holder writes its own. Closing releases the lock.
        // A failure leaves the old record, which only a message reads; the
        // lock is released by the close all the same.
        const int cleared = ::ftruncate(file_.get(), 0);
        static_cast<void>(cleared);
    }
}

Result<LockHolder> read_lock_holder(const Store& store) {
    try {
        const Result<std::string> text = read_file_at(
            store.descriptor(), std::string(LOCK_FILE), MAX_LOCK_FILE_BYTES);
        if (!text.ok()) {
            return text.status();
        }
        if (text.value().empty()) {
            return Status(StatusCode::NOT_FOUND,
                          "the lock file records no holder");
        }
        return parse_lock_holder(text.value());
    } catch (const std::bad_alloc&) {
        return Status(StatusCode::RESOURCE_EXHAUSTED,
                      "no memory to read the lock holder");
    }
}

Result<LockHolder> parse_lock_holder(std::string_view text) {
    if (text.size() > MAX_LOCK_FILE_BYTES) {
        return detail::TOO_LARGE;
    }
    if (text.empty()) {
        return Status(StatusCode::NOT_FOUND, "the lock file records no holder");
    }
    try {
        detail::Decoder decoder(text, MAX_LOCK_COMMAND_BYTES);
        Status status = decoder.begin_object();
        if (status.ok()) {
            status = decoder.header(LOCK_KIND);
        }
        Result<std::string> pid = decoder.field("pid");
        Result<std::string> command = decoder.field("command");
        if (status.ok()) {
            status = decoder.end_object();
        }
        if (status.ok()) {
            status = decoder.end();
        }
        if (status.code() == StatusCode::UNSUPPORTED) {
            return status;
        }
        if (!status.ok() || !pid.ok() || !command.ok()) {
            return detail::CORRUPT;
        }
        const std::optional<std::uint64_t> number = detail::parse_decimal(
            pid.value(),
            static_cast<std::uint64_t>(std::numeric_limits<pid_t>::max()));
        if (!number.has_value() || number.value() == 0 ||
            command.value().empty() ||
            !detail::is_free_text(command.value(), MAX_LOCK_COMMAND_BYTES)) {
            return detail::CORRUPT;
        }
        LockHolder holder;
        holder.pid = static_cast<std::int64_t>(number.value());
        holder.command = std::move(command).value();
        return holder;
    } catch (const std::bad_alloc&) {
        return Status(StatusCode::RESOURCE_EXHAUSTED,
                      "no memory to read the lock holder");
    }
}

Status check_held(const Store& store, const StoreLock& lock) {
    struct stat held {};
    if (lock.descriptor() < 0 || ::fstat(lock.descriptor(), &held) != 0) {
        return {StatusCode::IO_ERROR, "the lock held cannot be read"};
    }
    struct stat named {};
    if (::fstatat(store.descriptor(), std::string(LOCK_FILE).c_str(), &named,
                  AT_SYMLINK_NOFOLLOW) != 0) {
        return errno == ENOENT ? Status{StatusCode::FAILED_PRECONDITION,
                                        "the lock held is not this store's"}
                               : Status{StatusCode::IO_ERROR,
                                        "the store's lock cannot be read"};
    }
    if (held.st_dev != named.st_dev || held.st_ino != named.st_ino) {
        return {StatusCode::FAILED_PRECONDITION,
                "the lock held is not this store's"};
    }
    return {};
}

}  // namespace scada::confstore
