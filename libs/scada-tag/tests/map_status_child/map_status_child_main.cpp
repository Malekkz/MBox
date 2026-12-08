// The observer of the MapStatus tests (contract 3.3, 2.2; #117, #321): it
// observes the generation in the base directory given, maps the `proc`
// region of `io`, lowers its own limit of descriptors or of locked memory,
// and reads a tag of `io`, whose regions it can then not map. It writes
// what it saw (MapStatusSeen) to its standard output. Not installed.
//
// A program of its own, run by fork and exec, rather than a forked copy of
// the test binary: its heap is its own, so what earlier tests allocated
// cannot decide whether an allocation after the limit is lowered needs a
// new mapping (#321).
//
// Usage: scada-tag-test-map-status-child <base dir> <tagd uid>
//        descriptors|locked-memory

#include "map_status_seen.h"

#include "scada/tag/scada_tag.h"

#include <fcntl.h>
#include <linux/capability.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <array>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace {

using scada::tag::testing::LIMIT_DESCRIPTORS;
using scada::tag::testing::LIMIT_LOCKED_MEMORY;
using scada::tag::testing::MapStatusSeen;

enum class Limit : std::uint8_t { DESCRIPTORS, LOCKED_MEMORY };

// The largest block size the warm-up allocates, in bytes: larger blocks
// are mapped on their own by the allocators, a size the library's few
// allocations after the limit do not reach.
constexpr std::size_t WARM_UP_LARGEST = std::size_t{64} * 1024;

// Allocates and frees one block of each size up to WARM_UP_LARGEST, about
// 12 % apart, so that the allocator (and a sanitizer's, which maps its size
// classes in 64 KiB chunks) has memory for each size before the limit of
// locked memory is lowered: an allocation after that must not need a new
// mapping, whatever the library allocates (#321).
void warm_up_heap() {
    // Each size is about 1/WARM_UP_STEP larger than the one before.
    constexpr std::size_t WARM_UP_STEP = 8;
    for (std::size_t size = 1; size <= WARM_UP_LARGEST;
         size += size / WARM_UP_STEP + 1) {
        std::vector<std::byte> block(size);
        // Touched, so that the block is not left out.
        block.back() = std::byte{1};
    }
}

// Drops CAP_IPC_LOCK from the effective set, so that the limit of locked
// memory holds for this process even as root. 0 on success.
int drop_ipc_lock() {
    __user_cap_header_struct header{.version = _LINUX_CAPABILITY_VERSION_3,
                                    .pid = 0};
    std::array<__user_cap_data_struct, 2> data{};
    // NOLINTBEGIN(cppcoreguidelines-pro-type-vararg): syscall has no other form
    if (::syscall(SYS_capget, &header, data.data()) != 0) {
        return -1;
    }
    constexpr unsigned BITS = 32;
    data.at(CAP_IPC_LOCK / BITS).effective &= ~(1U << (CAP_IPC_LOCK % BITS));
    const long result = ::syscall(SYS_capset, &header, data.data());
    // NOLINTEND(cppcoreguidelines-pro-type-vararg)
    return result == 0 ? 0 : -1;
}

// The memory this process has locked now, in bytes, from VmLck in
// /proc/self/status; -1 if it cannot be read.
long locked_bytes() {
    std::ifstream status("/proc/self/status");
    std::string line;
    while (std::getline(status, line)) {
        if (line.starts_with("VmLck:")) {
            constexpr long BYTES_PER_KIB = 1024;
            return std::stol(line.substr(line.find_first_of("0123456789"))) *
                   BYTES_PER_KIB;
        }
    }
    return -1;
}

// Lowers `limit` so that the next region cannot be mapped, keeping the
// limits as they were in `saved`. Only an observer child calls it. 0 on
// success.
int lower(Limit limit, rlimit& saved) {
    if (limit == Limit::DESCRIPTORS) {
        // The lowest free descriptor becomes the limit: no new one fits.
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): open has no other form
        const int probe = ::open("/", O_RDONLY | O_CLOEXEC);
        if (probe < 0 || ::close(probe) != 0 ||
            ::getrlimit(RLIMIT_NOFILE, &saved) != 0) {
            return -1;
        }
        rlimit lowered = saved;
        lowered.rlim_cur = static_cast<rlim_t>(probe);
        return ::setrlimit(RLIMIT_NOFILE, &lowered);
    }
    // Every later mapping is locked, and none more may be: the limit is
    // what this child has locked now (VmLck, usually 0) plus 1 byte, since
    // mlockall needs a limit above 0, and no further page fits. What is
    // mapped now stays as it is. As root, CAP_IPC_LOCK would override the
    // limit, so it is dropped from the effective set first.
    const long locked = locked_bytes();
    if (locked < 0 || drop_ipc_lock() != 0 ||
        ::getrlimit(RLIMIT_MEMLOCK, &saved) != 0) {
        return -1;
    }
    rlimit lowered = saved;
    lowered.rlim_cur = static_cast<rlim_t>(locked) + 1;
    if (lowered.rlim_cur > saved.rlim_cur ||
        ::setrlimit(RLIMIT_MEMLOCK, &lowered) != 0) {
        return -1;
    }
    // The system call itself: the sanitizers' runtimes replace mlockall
    // and munlockall with calls that do nothing.
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): syscall has no other form
    return static_cast<int>(::syscall(SYS_mlockall, MCL_FUTURE));
}

// Gives `limit` back the value in `saved`, never more (and ends
// mlockall). 0 on success.
int restore(Limit limit, const rlimit& saved) {
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): as in `lower`
    if (limit == Limit::LOCKED_MEMORY && ::syscall(SYS_munlockall) != 0) {
        return -1;
    }
    return ::setrlimit(
        limit == Limit::DESCRIPTORS ? RLIMIT_NOFILE : RLIMIT_MEMLOCK, &saved);
}

// The steps of the observer.
void observe_with_limit(const scada_attach_opts& options, Limit limit,
                        MapStatusSeen& seen) {
    scada_ctx* ctx = nullptr;
    seen.observe = scada_tag_observe_opts(&options, &ctx);
    if (seen.observe != SCADA_OK) {
        return;
    }
    std::uint16_t io_index = 0;
    scada_proc_status_t status{};
    seen.proc_status = scada_proc_resolve(ctx, "io", &io_index);
    if (seen.proc_status == SCADA_OK) {
        seen.proc_status = scada_proc_status(ctx, io_index, &status);
    }
    seen.proc_down = status.down;
    warm_up_heap();
    rlimit saved{};
    seen.lowered = lower(limit, saved);
    std::uint32_t level = SCADA_INVALID_HANDLE;
    seen.resolve = scada_tag_resolve(ctx, "plant.level", &level);
    scada_value value{};
    seen.read = scada_tag_read(ctx, level, &value);
    seen.quality = value.quality;
    seen.flags = value.quality_flags;
    seen.first_status = scada_tag_map_status(ctx, &seen.first);
    seen.raised = restore(limit, saved);
    // A resolve looks again at a region still missing (section 11.2).
    seen.resolve_again = scada_tag_resolve(ctx, "plant.level", &level);
    value = scada_value{};
    seen.read_again = scada_tag_read(ctx, level, &value);
    seen.flags_again = value.quality_flags;
    static_cast<void>(scada_tag_map_status(ctx, &seen.second));
    scada_tag_detach(ctx);
}

// Writes all of `bytes` to standard output. True on success.
bool write_all(std::span<const std::byte> bytes) {
    while (!bytes.empty()) {
        const ssize_t sent = ::write(STDOUT_FILENO, bytes.data(), bytes.size());
        if (sent <= 0) {
            return false;
        }
        bytes = bytes.subspan(static_cast<std::size_t>(sent));
    }
    return true;
}

}  // namespace

int main(int argc, char** argv) {
    const std::span<char*> args(argv, static_cast<std::size_t>(argc));
    if (args.size() != 4) {
        return 2;
    }
    const std::string_view uid_text = args[2];
    std::int64_t uid = 0;
    const auto parsed = std::from_chars(uid_text.data(),
                                        uid_text.data() + uid_text.size(), uid);
    const std::string_view limit_text = args[3];
    if (parsed.ec != std::errc{} ||
        parsed.ptr != uid_text.data() + uid_text.size() ||
        (limit_text != LIMIT_DESCRIPTORS &&
         limit_text != LIMIT_LOCKED_MEMORY)) {
        return 2;
    }
    const scada_attach_opts options{
        .base_dir = args[1], .retain_dir = nullptr, .tagd_uid = uid};
    MapStatusSeen seen;
    observe_with_limit(options,
                       limit_text == LIMIT_DESCRIPTORS ? Limit::DESCRIPTORS
                                                       : Limit::LOCKED_MEMORY,
                       seen);
    return write_all(std::as_bytes(std::span(&seen, 1))) ? 0 : 1;
}
