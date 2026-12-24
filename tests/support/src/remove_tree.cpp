#include "remove_tree.h"

#include "scada/test/temp_directory.h"

#include <fcntl.h>
#include <sys/types.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstddef>
#include <filesystem>
#include <iterator>
#include <system_error>
#include <vector>

namespace scada::test::detail {

namespace {

// Ends a configfs item that is live, such as a gpio-sim chip, so that its
// directories can be removed: the kernel refuses to remove the directory
// of a live item. Nothing if `directory` has no `live` attribute.
void end_live(const std::filesystem::path& directory) noexcept {
    const std::filesystem::path live = directory / "live";
    // Not through a link: the attribute itself, or nothing.
    constexpr int FLAGS = O_WRONLY | O_CLOEXEC | O_NOFOLLOW;
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg,hicpp-vararg): open is variadic
    const int descriptor = ::open(live.c_str(), FLAGS);
    if (descriptor < 0) {
        return;
    }
    const char zero = '0';
    ssize_t written = ::write(descriptor, &zero, 1);
    while (written < 0 && errno == EINTR) {
        written = ::write(descriptor, &zero, 1);
    }
    static_cast<void>(::close(descriptor));
}

// The number of elements of `path`, to remove the deepest first.
std::ptrdiff_t depth(const std::filesystem::path& path) {
    return std::distance(path.begin(), path.end());
}

// configfs: a directory goes with its attributes, which cannot be
// unlinked, once the items below it are gone. Every directory below
// `directory` is removed, deepest first, then `directory` itself; a file
// is never unlinked, so on any other file system a file keeps its
// directory.
bool remove_configfs(const std::filesystem::path& directory) noexcept {
    try {
        end_live(directory);
        std::vector<std::filesystem::path> below;
        std::error_code error;
        for (std::filesystem::recursive_directory_iterator it(directory, error),
             end;
             !error && it != end; it.increment(error)) {
            if (it->is_directory(error) && !it->is_symlink(error)) {
                below.push_back(it->path());
            }
        }
        std::stable_sort(below.begin(), below.end(),
                         [](const std::filesystem::path& left,
                            const std::filesystem::path& right) {
                             return depth(left) > depth(right);
                         });
        for (const std::filesystem::path& each : below) {
            static_cast<void>(::rmdir(each.c_str()));
        }
        static_cast<void>(::rmdir(directory.c_str()));
        return !std::filesystem::exists(directory, error) && !error;
    } catch (...) {
        return false;
    }
}

}  // namespace

bool remove_tree(const std::filesystem::path& directory,
                 TempDirectory::Removal removal) noexcept {
    if (removal == TempDirectory::Removal::CONFIGFS) {
        return remove_configfs(directory);
    }
    std::error_code error;
    std::filesystem::remove_all(directory, error);
    return !std::filesystem::exists(directory, error) && !error;
}

}  // namespace scada::test::detail
