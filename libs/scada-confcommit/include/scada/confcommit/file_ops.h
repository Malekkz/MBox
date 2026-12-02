#ifndef SCADA_CONFCOMMIT_FILE_OPS_H
#define SCADA_CONFCOMMIT_FILE_OPS_H

// The file system calls that write the version store (configuration schemas
// contract 13.2, 13.4), behind one interface, so that the power-cut tests
// stop a commit after any one of them and check what the next start finds.
// Each call returns 0 or an errno value.

#include "scada/common/fd.h"

#include <sys/types.h>

#include <cstddef>
#include <span>
#include <string>

namespace scada::confcommit {

class FileOps {
public:
    FileOps() = default;
    virtual ~FileOps() = default;
    FileOps(const FileOps&) = delete;
    FileOps& operator=(const FileOps&) = delete;
    FileOps(FileOps&&) = delete;
    FileOps& operator=(FileOps&&) = delete;

    // mkdirat(2).
    [[nodiscard]] virtual int make_directory(int dir, const std::string& name,
                                             mode_t mode) noexcept = 0;
    // openat(2) of a directory: O_RDONLY | O_DIRECTORY | O_NOFOLLOW |
    // O_CLOEXEC.
    [[nodiscard]] virtual int open_directory(int dir, const std::string& name,
                                             Fd& out) noexcept = 0;
    // openat(2): O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC.
    [[nodiscard]] virtual int create_file(int dir, const std::string& name,
                                          mode_t mode, Fd& out) noexcept = 0;
    // openat(2): O_WRONLY | O_APPEND | O_NOFOLLOW | O_CLOEXEC; O_CREAT with
    // `mode` if `create`.
    [[nodiscard]] virtual int open_append(int dir, const std::string& name,
                                          bool create, mode_t mode,
                                          Fd& out) noexcept = 0;
    // write(2) of all of `bytes`, in a loop.
    [[nodiscard]] virtual int write_all(
        int file, std::span<const char> bytes) noexcept = 0;
    // fsync(2), of a file or a directory.
    [[nodiscard]] virtual int sync(int file) noexcept = 0;
    // ftruncate(2).
    [[nodiscard]] virtual int truncate(int file, off_t size) noexcept = 0;
    // fchown(2) and fchmod(2). A uid or gid of -1 leaves it.
    [[nodiscard]] virtual int set_owner(int file, uid_t uid,
                                        gid_t gid) noexcept = 0;
    [[nodiscard]] virtual int set_mode(int file, mode_t mode) noexcept = 0;
    // renameat(2) within one directory.
    [[nodiscard]] virtual int rename(int dir, const std::string& from,
                                     const std::string& target) noexcept = 0;
    // renameat2(2) with RENAME_EXCHANGE within one directory: `first` and
    // `second` swap names in one step, so a power cut leaves one or the
    // other under each name, never neither (13.2, `staging/`). Both must
    // exist.
    [[nodiscard]] virtual int exchange(int dir, const std::string& first,
                                       const std::string& second) noexcept = 0;
    // symlinkat(2).
    [[nodiscard]] virtual int make_link(const std::string& target, int dir,
                                        const std::string& name) noexcept = 0;
    // unlinkat(2); `directory` for AT_REMOVEDIR.
    [[nodiscard]] virtual int remove(int dir, const std::string& name,
                                     bool directory) noexcept = 0;

    // The size a history line may not take the history past; the history is
    // rotated first (13.2). The system's is MAX_HISTORY_BYTES, 4 MiB; a test
    // gives a smaller one so that a rotation costs a few KiB. A value above
    // MAX_HISTORY_BYTES, the reader's bound, is taken as MAX_HISTORY_BYTES.
    [[nodiscard]] virtual std::size_t history_rotation_bytes() const noexcept;
};

// The operating system's calls.
[[nodiscard]] FileOps& system_file_ops() noexcept;

}  // namespace scada::confcommit

#endif  // SCADA_CONFCOMMIT_FILE_OPS_H
