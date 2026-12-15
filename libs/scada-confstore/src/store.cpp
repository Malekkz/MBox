#include "scada/confstore/store.h"

#include "scada/common/fd.h"
#include "scada/common/result.h"
#include "scada/common/static_string.h"
#include "scada/common/status.h"
#include "scada/confstore/layout.h"
#include "scada/confstore/records.h"
#include "status_of.h"

#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <new>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace scada::confstore {

namespace detail {

Status status_of(int error, StaticString what) noexcept {
    switch (error) {
        case ENOENT:
            return {StatusCode::NOT_FOUND, what};
        case EACCES:
        case EPERM:
            return {StatusCode::PERMISSION_DENIED, what};
        case ENOMEM:
        case EMFILE:
        case ENFILE:
            return {StatusCode::RESOURCE_EXHAUSTED, what};
        // A store that cannot be reached as configured: a link loop, too
        // long a path, a part of it not a directory, a device that is not
        // there. A retry does not fix it, so it does not pass as an I/O
        // error would (#437; Q14 of D-292).
        case ELOOP:
        case ENAMETOOLONG:
        case ENOTDIR:
        case ENXIO:
        case ENODEV:
            return {StatusCode::FAILED_PRECONDITION, what};
        // EIO and the rest: storage trouble a retry may outlast (D-292).
        default:
            return {StatusCode::IO_ERROR, what};
    }
}

}  // namespace detail

namespace {

using detail::status_of;

constexpr Status NO_MEMORY{StatusCode::RESOURCE_EXHAUSTED,
                           "no memory to read the version store"};
constexpr Status STORE_DAMAGED{StatusCode::DATA_CORRUPT,
                               "the version store is not in its layout"};
constexpr Status VERSION_GONE{StatusCode::NOT_FOUND,
                              "the version was removed while it was read"};
constexpr Status META_MISMATCH{StatusCode::DATA_CORRUPT,
                               "a version's meta.json names another version"};

// `versions/<18 digits>` fits; a longer target is not one the store wrote.
constexpr std::size_t LINK_BUFFER = 64;

// Opens the directory `name` in `dir`, not following a link.
Result<Fd> open_directory_at(int dir, const std::string& name) {
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): openat has no other form
    Fd opened(::openat(dir, name.c_str(),
                       O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
    if (!opened.valid()) {
        const int error = errno;
        if (error == ENOTDIR || error == ELOOP) {
            return STORE_DAMAGED;
        }
        return status_of(error,
                         "a directory of the version store cannot be "
                         "opened");
    }
    return opened;
}

// True unless `name` is certainly absent from `dir`: an error other than
// ENOENT counts as present, so that it never turns damage into "gone".
bool name_present(int dir, const std::string& name) noexcept {
    struct stat info {};
    return ::fstatat(dir, name.c_str(), &info, AT_SYMLINK_NOFOLLOW) == 0 ||
           errno != ENOENT;
}

struct DirCloser {
    void operator()(DIR* stream) const noexcept {
        static_cast<void>(::closedir(stream));
    }
};

Result<VersionListing> list_entries(int versions_dir) {
    // fdopendir takes the descriptor it is given; it gets a copy, so that
    // `versions_dir` stays open. On success the stream owns the copy.
    const int copy = ::fcntl(versions_dir, F_DUPFD_CLOEXEC, 0);
    if (copy < 0) {
        return status_of(errno, "versions/ cannot be listed");
    }
    const std::unique_ptr<DIR, DirCloser> stream(::fdopendir(copy));
    if (stream == nullptr) {
        const int error = errno;
        static_cast<void>(::close(copy));
        return status_of(error, "versions/ cannot be listed");
    }
    VersionListing listing;
    while (true) {
        errno = 0;
        // NOLINTNEXTLINE(concurrency-mt-unsafe): the stream belongs to this call alone; readdir is safe on separate streams
        const dirent* entry = ::readdir(stream.get());
        if (entry == nullptr) {
            if (errno != 0) {
                return status_of(errno, "versions/ cannot be listed");
            }
            return listing;
        }
        const std::string_view name(static_cast<const char*>(entry->d_name));
        if (name == "." || name == "..") {
            continue;
        }
        const VersionEntry classified = classify_version_entry(name);
        if (classified.kind == EntryKind::OTHER) {
            ++listing.ignored;
            if (listing.ignored_names.size() < MAX_IGNORED_NAMES) {
                listing.ignored_names.emplace_back(name);
            }
            continue;
        }
        if (listing.entries.size() == MAX_VERSION_ENTRIES) {
            return Status(StatusCode::OUT_OF_RANGE,
                          "versions/ holds more entries than its bound");
        }
        listing.entries.push_back(classified);
    }
}

}  // namespace

Result<std::string> read_file_at(int dir, const std::string& name,
                                 std::size_t max_bytes) {
    // O_NONBLOCK: opening a FIFO put in a file's place must not block; it is
    // then refused as not a regular file.
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): openat has no other form
    const Fd file(::openat(dir, name.c_str(),
                           O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC));
    if (!file.valid()) {
        const int error = errno;
        if (error == ELOOP) {
            return Status(StatusCode::FAILED_PRECONDITION,
                          "a store file is a link");
        }
        return status_of(error, "a store file cannot be opened");
    }
    struct stat info {};
    if (::fstat(file.get(), &info) != 0) {
        return status_of(errno, "a store file cannot be read");
    }
    if (!S_ISREG(info.st_mode)) {
        return Status(StatusCode::FAILED_PRECONDITION,
                      "a store file is not a regular file");
    }
    if (info.st_size < 0 ||
        static_cast<std::uint64_t>(info.st_size) > max_bytes) {
        return Status(StatusCode::OUT_OF_RANGE,
                      "a store file is larger than its bound");
    }
    try {
        std::string text(static_cast<std::size_t>(info.st_size), '\0');
        const std::span<char> whole(text);
        std::size_t done = 0;
        while (done < whole.size()) {
            const std::span<char> rest = whole.subspan(done);
            const ssize_t got = ::pread(file.get(), rest.data(), rest.size(),
                                        static_cast<off_t>(done));
            if (got < 0 && errno == EINTR) {
                continue;
            }
            if (got <= 0) {
                return Status(StatusCode::IO_ERROR,
                              "a store file cannot be read in full");
            }
            done += static_cast<std::size_t>(got);
        }
        // A byte past the size fstat gave: the file grew while it was read.
        std::array<char, 1> extra{};
        ssize_t more = -1;
        while (more < 0) {
            more = ::pread(file.get(), extra.data(), extra.size(),
                           static_cast<off_t>(done));
            if (more < 0 && errno != EINTR) {
                break;
            }
        }
        if (more != 0) {
            return Status(StatusCode::IO_ERROR,
                          "a store file changed while it was read");
        }
        return text;
    } catch (const std::bad_alloc&) {
        return NO_MEMORY;
    }
}

Result<Store> Store::open(const std::string& root) {
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): open has no other form
    Fd dir(::open(root.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC));
    if (!dir.valid()) {
        const int error = errno;
        if (error == ENOTDIR) {
            return Status(StatusCode::FAILED_PRECONDITION,
                          "the version store is not a directory");
        }
        return status_of(error, "the version store cannot be opened");
    }
    return Store(std::move(dir));
}

Result<VersionNumber> Store::active_number() const {
    std::array<char, LINK_BUFFER> buffer{};
    const ssize_t got =
        ::readlinkat(dir_.get(), std::string(ACTIVE_LINK).c_str(),
                     buffer.data(), buffer.size());
    if (got < 0) {
        const int error = errno;
        if (error == EINVAL) {
            // `active` exists and is not a link.
            return STORE_DAMAGED;
        }
        return status_of(error, "active cannot be read");
    }
    if (static_cast<std::size_t>(got) == buffer.size()) {
        return STORE_DAMAGED;
    }
    const std::optional<VersionNumber> number = parse_link_target(
        std::string_view(buffer.data(), static_cast<std::size_t>(got)));
    if (!number.has_value()) {
        return STORE_DAMAGED;
    }
    return number.value();
}

Result<Version> Store::open_version(VersionNumber number) const {
    if (number == 0 || number > MAX_VERSION) {
        return Status(StatusCode::INVALID_ARGUMENT, "no such version number");
    }
    try {
        Result<Fd> versions =
            open_directory_at(dir_.get(), std::string(VERSIONS_DIR));
        if (!versions.ok()) {
            return versions.status();
        }
        const std::string name = version_name(number);
        Result<Fd> dir = open_directory_at(versions.value().get(), name);
        if (!dir.ok()) {
            return dir.status();
        }
        step(ReadStep::BEFORE_META, number);
        Status failure;
        const Result<std::string> text = read_file_at(
            dir.value().get(), std::string(META_FILE), MAX_META_BYTES);
        Result<Meta> meta = text.ok() ? read_meta(text.value()) : text.status();
        if (!text.ok()) {
            // A version directory without its meta.json is not a version.
            const StatusCode code = text.status().code();
            failure = code == StatusCode::NOT_FOUND ||
                              code == StatusCode::FAILED_PRECONDITION ||
                              code == StatusCode::OUT_OF_RANGE
                          ? STORE_DAMAGED
                          : text.status();
        } else if (!meta.ok()) {
            failure = STORE_DAMAGED;
        } else if (meta.value().version != number) {
            failure = META_MISMATCH;
        }
        if (!failure.ok()) {
            // Retention renames a version to `<n>.del` before it empties it
            // (13.2), so a version read while it goes looks damaged. If its
            // name is gone, it was removed, not damaged.
            if (!name_present(versions.value().get(), name)) {
                return VERSION_GONE;
            }
            return failure;
        }
        Version version;
        version.number = number;
        version.dir = std::move(dir).value();
        version.meta = std::move(meta).value();
        return version;
    } catch (const std::bad_alloc&) {
        return NO_MEMORY;
    }
}

Result<Version> Store::open_active() const {
    const Result<VersionNumber> number = active_number();
    if (!number.ok()) {
        return number.status();
    }
    Result<Version> version = open_version(number.value());
    if (!version.ok() && version.status().code() == StatusCode::NOT_FOUND) {
        // The link was read, so there is an `active`: the version it named
        // went between the read and the open.
        return Status(StatusCode::UNAVAILABLE,
                      "the version active named is gone; read active again");
    }
    return version;
}

Result<VersionListing> Store::list_versions() const {
    try {
        const Result<Fd> versions =
            open_directory_at(dir_.get(), std::string(VERSIONS_DIR));
        if (!versions.ok()) {
            return versions.status();
        }
        return list_entries(versions.value().get());
    } catch (const std::bad_alloc&) {
        return NO_MEMORY;
    }
}

Result<Version> Store::version_for_generation(std::string_view config_hash,
                                              ChoiceReport& report) const {
    report = ChoiceReport{};
    const Result<VersionNumber> active_link = active_number();
    if (!active_link.ok()) {
        return active_link.status();
    }
    Result<Version> active = open_active();
    if (!active.ok()) {
        report.failed = active_link.value();
        return active;
    }
    if (active.value().meta.config_hash == config_hash) {
        return active;
    }
    const VersionNumber active_version = active.value().number;
    const Result<VersionListing> listing = list_versions();
    if (!listing.ok()) {
        return listing.status();
    }
    try {
        std::vector<VersionNumber> older;
        for (const VersionEntry& entry : listing.value().entries) {
            if (entry.kind == EntryKind::VERSION &&
                entry.number < active_version) {
                older.push_back(entry.number);
            }
        }
        std::sort(older.begin(), older.end(), std::greater<>());
        for (const VersionNumber number : older) {
            step(ReadStep::BEFORE_OPEN, number);
            Result<Version> candidate = open_version(number);
            if (!candidate.ok()) {
                // Removed since the listing (retention): passed over. Any
                // other error, a damaged version included, is returned, so
                // that no version is skipped for an older one with the same
                // hash and another configuration.
                if (candidate.status().code() == StatusCode::NOT_FOUND) {
                    report.passed_over.push_back(number);
                    continue;
                }
                report.failed = number;
                return candidate.status();
            }
            if (candidate.value().meta.config_hash == config_hash) {
                return candidate;
            }
        }
    } catch (const std::bad_alloc&) {
        return NO_MEMORY;
    }
    return Status(StatusCode::NOT_FOUND,
                  "no version carries the generation's config_hash");
}

}  // namespace scada::confstore
