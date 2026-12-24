#ifndef SCADA_TEST_TEMP_DIRECTORY_H
#define SCADA_TEST_TEMP_DIRECTORY_H

// Test support: a temporary directory that is removed even when the test
// process is killed. Linux only.

#include "scada/test/child_process.h"

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string_view>

namespace scada::test {

// A new directory in the temporary directory of the system, removed with
// everything in it when the object is destroyed. A small cleaner process
// (`scada-test-cleaner`) waits beside the test: if the test process ends
// without destroying the object (SIGKILL, a CTest timeout, a crash), the
// cleaner removes the directory (decision D-48). The cleaner has left its
// parent's process tree and session, so a CTest timeout or a signal to the
// process group does not reach it.
class TempDirectory {
public:
    // How the directory is removed, by the object and by its cleaner.
    enum class Removal : std::uint8_t {
        // Everything in it, as `rm -r` does.
        EVERYTHING,
        // A configfs item, such as a gpio-sim chip: its `live` attribute,
        // if it has one, is set to 0, then every directory in it is
        // removed, deepest first, and the directory itself. configfs
        // removes the attributes with their directory and refuses to
        // unlink them; no file is ever unlinked.
        CONFIGFS,
    };

    // Creates the directory `<prefix>XXXXXX`, X replaced by mkdtemp(), and
    // starts its cleaner, waiting until it runs. Nothing if either fails;
    // nothing is left behind then.
    [[nodiscard]] static std::optional<TempDirectory> create(
        std::string_view prefix);

    // As create(), in the existing directory `parent` in place of the
    // temporary directory of the system, removed as `removal` says. The
    // cleaner removes it as well.
    [[nodiscard]] static std::optional<TempDirectory> create_in(
        const std::filesystem::path& parent, std::string_view prefix,
        Removal removal = Removal::EVERYTHING);

    // Removes the directory, then lets the cleaner go and waits until it
    // has ended.
    ~TempDirectory();

    // Removes the directory now, then lets the cleaner go and waits until
    // it has ended. True if the directory is gone. A removal that fails
    // does not let the cleaner go: it tries again for about 5 s (D-48),
    // and the result says whether it got there. Called again, or by the
    // destructor afterwards, it does nothing and gives the same result.
    [[nodiscard]] bool remove();
    TempDirectory(TempDirectory&& other) noexcept;
    TempDirectory(const TempDirectory&) = delete;
    TempDirectory& operator=(const TempDirectory&) = delete;
    TempDirectory& operator=(TempDirectory&&) = delete;

    // The absolute path of the directory.
    [[nodiscard]] const std::filesystem::path& path() const noexcept {
        return path_;
    }

    // The process id of the cleaner, for the test of the cleaner itself.
    [[nodiscard]] int cleaner_pid() const noexcept { return cleaner_pid_; }

private:
    TempDirectory() = default;

    std::filesystem::path path_;
    Removal removal_ = Removal::EVERYTHING;
    // remove()'s result, once it has run.
    std::optional<bool> removed_;
    int cleaner_pid_ = -1;
    // Our end of the cleaner's standard input, a socket. A byte in it lets the
    // cleaner go; end of file without a byte means the test process is
    // gone.
    UniqueFd release_;
    // The read end of the cleaner's standard output: one byte once it runs,
    // end of file once it has ended.
    UniqueFd cleaner_out_;
};

// The directory of POSIX shared memory, /dev/shm, if it is a tmpfs: the
// file system the tag database lives on in production. Nothing if it is
// missing or on another file system. A test that counts the page faults
// of a thread writing to a shared mapping keeps its files there: on a
// disk file system, writeback write-protects a written page again, and
// the next write to it faults (decision D-332).
[[nodiscard]] std::optional<std::filesystem::path> tmpfs_shared_memory();

}  // namespace scada::test

#endif  // SCADA_TEST_TEMP_DIRECTORY_H
