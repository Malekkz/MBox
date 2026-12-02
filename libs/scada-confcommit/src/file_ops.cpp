#include "scada/confcommit/file_ops.h"

#include "scada/common/fd.h"
#include "scada/confstore/records.h"

#include <fcntl.h>
#include <stdio.h>  // NOLINT(modernize-deprecated-headers): renameat and renameat2 are declared here, not in <cstdio>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include <cerrno>
#include <cstddef>
#include <span>
#include <string>

namespace scada::confcommit {

namespace {

class SystemFileOps final : public FileOps {
public:
    int make_directory(int dir, const std::string& name,
                       mode_t mode) noexcept override {
        return ::mkdirat(dir, name.c_str(), mode) == 0 ? 0 : errno;
    }

    int open_directory(int dir, const std::string& name,
                       Fd& out) noexcept override {
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): openat has no other form
        out = Fd(::openat(dir, name.c_str(),
                          O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
        return out.valid() ? 0 : errno;
    }

    int create_file(int dir, const std::string& name, mode_t mode,
                    Fd& out) noexcept override {
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): openat has no other form
        out = Fd(::openat(dir, name.c_str(),
                          O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC,
                          mode));
        return out.valid() ? 0 : errno;
    }

    int open_append(int dir, const std::string& name, bool create, mode_t mode,
                    Fd& out) noexcept override {
        const int flags = O_WRONLY | O_APPEND | O_NOFOLLOW | O_CLOEXEC |
                          (create ? O_CREAT : 0);
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): openat has no other form
        out = Fd(::openat(dir, name.c_str(), flags, mode));
        return out.valid() ? 0 : errno;
    }

    int write_all(int file, std::span<const char> bytes) noexcept override {
        while (!bytes.empty()) {
            const ssize_t wrote = ::write(file, bytes.data(), bytes.size());
            if (wrote < 0 && errno == EINTR) {
                continue;
            }
            if (wrote <= 0) {
                return wrote < 0 ? errno : EIO;
            }
            bytes = bytes.subspan(static_cast<std::size_t>(wrote));
        }
        return 0;
    }

    int sync(int file) noexcept override {
        return ::fsync(file) == 0 ? 0 : errno;
    }

    int truncate(int file, off_t size) noexcept override {
        return ::ftruncate(file, size) == 0 ? 0 : errno;
    }

    int set_owner(int file, uid_t uid, gid_t gid) noexcept override {
        return ::fchown(file, uid, gid) == 0 ? 0 : errno;
    }

    int set_mode(int file, mode_t mode) noexcept override {
        return ::fchmod(file, mode) == 0 ? 0 : errno;
    }

    int rename(int dir, const std::string& from,
               const std::string& target) noexcept override {
        return ::renameat(dir, from.c_str(), dir, target.c_str()) == 0 ? 0
                                                                       : errno;
    }

    int exchange(int dir, const std::string& first,
                 const std::string& second) noexcept override {
        return ::renameat2(dir, first.c_str(), dir, second.c_str(),
                           RENAME_EXCHANGE) == 0
                   ? 0
                   : errno;
    }

    int make_link(const std::string& target, int dir,
                  const std::string& name) noexcept override {
        return ::symlinkat(target.c_str(), dir, name.c_str()) == 0 ? 0 : errno;
    }

    int remove(int dir, const std::string& name,
               bool directory) noexcept override {
        return ::unlinkat(dir, name.c_str(), directory ? AT_REMOVEDIR : 0) == 0
                   ? 0
                   : errno;
    }
};

}  // namespace

std::size_t FileOps::history_rotation_bytes() const noexcept {
    return confstore::MAX_HISTORY_BYTES;
}

FileOps& system_file_ops() noexcept {
    // The calls of the operating system: no state, one for the process.
    static SystemFileOps ops;
    return ops;
}

}  // namespace scada::confcommit
