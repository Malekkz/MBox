#include "tree_io.h"

#include "scada/common/fd.h"
#include "scada/common/result.h"
#include "scada/common/static_string.h"
#include "scada/common/status.h"
#include "scada/confcommit/file_ops.h"
#include "scada/confcommit/writer.h"

#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstddef>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace scada::confcommit::detail {

namespace {

// The most entries one removal takes: far above a tree's 20,000 files and
// their directories, so that a `.tmp` or `.del` left by any writer is
// always removed, however deep (the review of PR 257).
constexpr std::size_t MAX_REMOVED_ENTRIES = 1'000'000;
constexpr Status TOO_MANY_TO_REMOVE{
    StatusCode::OUT_OF_RANGE,
    "a directory to remove holds more than 1,000,000 entries"};

struct DirCloser {
    void operator()(DIR* stream) const noexcept {
        static_cast<void>(::closedir(stream));
    }
};

bool is_name_character(char character) noexcept {
    const bool digit = character >= '0' && character <= '9';
    const bool lower = character >= 'a' && character <= 'z';
    const bool upper = character >= 'A' && character <= 'Z';
    return digit || lower || upper || character == '.' || character == '_' ||
           character == '-';
}

// Removes what `dir` holds, each entry judged by `fstatat` without
// following a link. A version's directory holds `tree/`, one level above
// the tree's own depth: nothing removed is deeper than that.
}  // namespace

Status status_of(int error, StaticString what) noexcept {
    switch (error) {
        case 0:
            return {};
        case ENOENT:
            return {StatusCode::NOT_FOUND, what};
        case EEXIST:
            return {StatusCode::ALREADY_EXISTS, what};
        case EACCES:
        case EPERM:
            return {StatusCode::PERMISSION_DENIED, what};
        case ENOSPC:
        case ENOMEM:
        case EMFILE:
        case ENFILE:
            return {StatusCode::RESOURCE_EXHAUSTED, what};
        default:
            return {StatusCode::IO_ERROR, what};
    }
}

Status write_new_file(FileOps& ops, int dir, const std::string& name,
                      std::string_view bytes, const StoreOwner& owner) {
    Fd file;
    if (const int error = ops.create_file(dir, name, FILE_MODE, file);
        error != 0) {
        return status_of(error, "a file of the store cannot be created");
    }
    if (const int error = ops.set_owner(file.get(), owner.uid, owner.gid);
        error != 0) {
        return status_of(error,
                         "a file of the store cannot be given its "
                         "owner");
    }
    // The umask may have taken bits off the mode of the create.
    if (const int error = ops.set_mode(file.get(), FILE_MODE); error != 0) {
        return status_of(error,
                         "a file of the store cannot be given its "
                         "mode");
    }
    if (const int error = ops.write_all(file.get(), bytes); error != 0) {
        return status_of(error, "a file of the store cannot be written");
    }
    if (const int error = ops.sync(file.get()); error != 0) {
        return status_of(error, "a file of the store cannot be synced");
    }
    return {};
}

Result<Fd> make_owned_directory(FileOps& ops, int dir, const std::string& name,
                                const StoreOwner& owner) {
    if (const int error = ops.make_directory(dir, name, DIRECTORY_MODE);
        error != 0) {
        return status_of(error, "a directory of the store cannot be made");
    }
    Result<Fd> opened = open_directory(ops, dir, name);
    if (!opened.ok()) {
        return opened;
    }
    if (const int error =
            ops.set_owner(opened.value().get(), owner.uid, owner.gid);
        error != 0) {
        return status_of(error,
                         "a directory of the store cannot be given "
                         "its owner");
    }
    // After the owner: a change of owner clears the set-group-id bit.
    if (const int error = ops.set_mode(opened.value().get(), DIRECTORY_MODE);
        error != 0) {
        return status_of(error,
                         "a directory of the store cannot be given "
                         "its mode");
    }
    return opened;
}

Result<Fd> open_directory(FileOps& ops, int dir, const std::string& name) {
    Fd opened;
    if (const int error = ops.open_directory(dir, name, opened); error != 0) {
        if (error == ENOTDIR || error == ELOOP) {
            return Status(StatusCode::DATA_CORRUPT,
                          "a directory of the store is not a directory");
        }
        return status_of(error, "a directory of the store cannot be opened");
    }
    return opened;
}

Result<std::vector<std::string>> list_names(int dir, std::size_t limit) {
    // fdopendir takes the descriptor it is given; it gets a copy.
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): fcntl has no other form
    const int copy = ::fcntl(dir, F_DUPFD_CLOEXEC, 0);
    if (copy < 0) {
        return status_of(errno, "a directory of the store cannot be listed");
    }
    const std::unique_ptr<DIR, DirCloser> stream(::fdopendir(copy));
    if (stream == nullptr) {
        const int error = errno;
        static_cast<void>(::close(copy));
        return status_of(error, "a directory of the store cannot be listed");
    }
    // Back to the start: the copy shares its position with `dir`.
    ::rewinddir(stream.get());
    std::vector<std::string> names;
    while (true) {
        errno = 0;
        // NOLINTNEXTLINE(concurrency-mt-unsafe): the stream belongs to this call alone; readdir is safe on separate streams
        const dirent* entry = ::readdir(stream.get());
        if (entry == nullptr) {
            if (errno != 0) {
                return status_of(errno,
                                 "a directory of the store cannot be listed");
            }
            std::sort(names.begin(), names.end());
            return names;
        }
        const std::string_view name(static_cast<const char*>(entry->d_name));
        if (name == "." || name == "..") {
            continue;
        }
        if (names.size() == limit) {
            return Status(StatusCode::OUT_OF_RANGE,
                          "a directory of the store holds too many entries");
        }
        names.emplace_back(name);
    }
}

Status remove_tree(FileOps& ops, int dir, const std::string& name) {
    Result<Fd> top = open_directory(ops, dir, name);
    if (!top.ok()) {
        return top.status();
    }
    Fd current = std::move(top).value();
    // The names from `name` down to the directory open as `current`.
    std::vector<std::string> path;
    std::size_t removed = 0;
    while (true) {
        const Result<std::vector<std::string>> names =
            list_names(current.get(), MAX_REMOVED_ENTRIES - removed + 1);
        if (!names.ok()) {
            return names.status().code() == StatusCode::OUT_OF_RANGE
                       ? TOO_MANY_TO_REMOVE
                       : names.status();
        }
        // The files go first; then the first directory is entered, and
        // the others wait for the next listing.
        const std::string* inner = nullptr;
        for (const std::string& entry : names.value()) {
            struct stat info {};
            if (::fstatat(current.get(), entry.c_str(), &info,
                          AT_SYMLINK_NOFOLLOW) != 0) {
                return status_of(errno, "an entry to remove cannot be read");
            }
            if (S_ISDIR(info.st_mode)) {
                inner = inner == nullptr ? &entry : inner;
                continue;
            }
            if (const int error = ops.remove(current.get(), entry, false);
                error != 0) {
                return status_of(error, "an entry cannot be removed");
            }
            if (++removed > MAX_REMOVED_ENTRIES) {
                return TOO_MANY_TO_REMOVE;
            }
        }
        if (inner != nullptr) {
            Result<Fd> child = open_directory(ops, current.get(), *inner);
            if (!child.ok()) {
                return child.status();
            }
            path.push_back(*inner);
            current = std::move(child).value();
            continue;
        }
        if (path.empty()) {
            break;
        }
        // Empty: back up through `..`, which is never a link, and remove it.
        Result<Fd> parent = open_directory(ops, current.get(), "..");
        if (!parent.ok()) {
            return parent.status();
        }
        current = std::move(parent).value();
        if (const int error = ops.remove(current.get(), path.back(), true);
            error != 0) {
            return status_of(error, "a directory cannot be removed");
        }
        path.pop_back();
        if (++removed > MAX_REMOVED_ENTRIES) {
            return TOO_MANY_TO_REMOVE;
        }
    }
    if (const int error = ops.remove(dir, name, true); error != 0) {
        return status_of(error, "a directory cannot be removed");
    }
    return {};
}

bool is_tree_name(std::string_view name) noexcept {
    return !name.empty() && name.size() <= MAX_NAME_BYTES &&
           name.front() != '.' && std::ranges::all_of(name, is_name_character);
}

bool split_tree_path(std::string_view path, std::vector<std::string>& parts) {
    parts.clear();
    if (path.empty() || path.size() > MAX_TREE_PATH_BYTES) {
        return false;
    }
    while (true) {
        const std::size_t slash = path.find('/');
        const std::string_view part = path.substr(0, slash);
        if (!is_tree_name(part) || parts.size() == MAX_TREE_DEPTH) {
            return false;
        }
        parts.emplace_back(part);
        if (slash == std::string_view::npos) {
            return true;
        }
        path = path.substr(slash + 1);
    }
}

}  // namespace scada::confcommit::detail
