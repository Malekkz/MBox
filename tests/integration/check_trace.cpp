// The tracer of a check mode's system calls (see check_trace.h).

#include "check_trace.h"

#include "scada/common/fd.h"
#include "scada/common/result.h"
#include "scada/conf/check_run.h"
#include "scada/confchild/check_user.h"
#include "scada/driver/load.h"
#include "scada/test/temp_directory.h"

#include <elf.h>
#include <fcntl.h>
#include <grp.h>
#include <linux/openat2.h>
#include <linux/prctl.h>
#include <poll.h>
#include <signal.h>  // NOLINT(modernize-deprecated-headers): raise and the signal numbers, with the POSIX calls of this file
#include <sys/prctl.h>
#include <sys/ptrace.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <ios>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

namespace scada::test {
namespace {

namespace fs = std::filesystem;

constexpr int INPUT_FD = 3;
// The check user when the system has no `scada-check`: nobody, as the
// stage-7 tests run as root take it.
constexpr uid_t NOBODY_UID = 65534;
constexpr gid_t NOBODY_GID = 65534;
constexpr std::size_t PATH_BYTES = 4096;
constexpr std::size_t READ_CHUNK = 65536;
// How much of a tracee's string is read at a time.
constexpr std::size_t TRACEE_CHUNK = 256;
// The stop of a system call, with PTRACE_O_TRACESYSGOOD (ptrace(2)).
constexpr int SYSCALL_STOP = SIGTRAP | 0x80;
// Where a ptrace event sits in a wait status (ptrace(2)).
constexpr int EVENT_SHIFT = 16;
// Where the child moves the expanded file before it puts it at 3.
constexpr int MOVED_FD_FLOOR = 10;
// The exit status of a child whose set-up before exec failed.
constexpr int SETUP_FAILED = 120;

// The calls a check may make, as seen in its runs and no more: the start
// of a program (memory, its own signal mask, limits, the random seed), the
// read of descriptor 3 and the zone files, its two outputs, futexes of the
// C++ runtime, a signal to itself (abort), the one prctl that makes it
// non-dumpable (D-418) and the exit. Every other call is
// a violation. Calls an architecture lacks are left out.
const std::set<std::uint64_t>& allowed_calls() {
    static const std::set<std::uint64_t> CALLS = [] {
        std::set<std::uint64_t> calls{
            SYS_read,
            SYS_pread64,
            SYS_write,
            SYS_close,
            SYS_fstat,
            SYS_newfstatat,
            SYS_mmap,
            SYS_munmap,
            SYS_mprotect,
            SYS_brk,
            SYS_mremap,
            SYS_madvise,
            SYS_openat,
            SYS_fcntl,
            SYS_rt_sigaction,
            SYS_rt_sigprocmask,
            SYS_rt_sigreturn,
            SYS_exit,
            SYS_exit_group,
            SYS_set_tid_address,
            SYS_set_robust_list,
            SYS_prlimit64,
            SYS_getrandom,
            SYS_futex,
            SYS_faccessat,
            SYS_getpid,
            SYS_gettid,
            SYS_tgkill,
            SYS_execve,
            SYS_prctl,
        };
#if defined(SYS_rseq)
        calls.insert(SYS_rseq);
#endif
#if defined(SYS_statx)
        calls.insert(SYS_statx);
#endif
#if defined(SYS_openat2)
        calls.insert(SYS_openat2);
#endif
#if defined(SYS_faccessat2)
        calls.insert(SYS_faccessat2);
#endif
#if defined(SYS_arch_prctl)
        calls.insert(SYS_arch_prctl);
#endif
#if defined(SYS_access)
        calls.insert(SYS_access);
#endif
#if defined(SYS_open)
        calls.insert(SYS_open);
#endif
        return calls;
    }();
    return CALLS;
}

// The whole of the file at `path`, or nothing.
std::vector<unsigned char> file_bytes(const fs::path& path) {
    std::error_code error;
    const std::uintmax_t size = fs::file_size(path, error);
    if (error) {
        return {};
    }
    std::vector<unsigned char> bytes(static_cast<std::size_t>(size));
    std::ifstream file(path, std::ios::binary);
    std::streamsize got = 0;
    for (unsigned char& byte : bytes) {
        char one = 0;
        if (!file.get(one)) {
            break;
        }
        byte = static_cast<unsigned char>(one);
        ++got;
    }
    if (got != static_cast<std::streamsize>(bytes.size())) {
        return {};
    }
    return bytes;
}

// The little-endian unsigned number of `size` bytes at `offset`, or 0
// past the end.
std::uint64_t little_endian(std::span<const unsigned char> bytes,
                            std::uint64_t offset, std::size_t size) {
    constexpr unsigned BYTE_BITS = 8;
    if (offset > bytes.size() || size > bytes.size() - offset) {
        return 0;
    }
    std::uint64_t value = 0;
    for (std::size_t index = size; index > 0; --index) {
        value = (value << BYTE_BITS) | bytes[offset + index - 1];
    }
    return value;
}

// The names of an ELF file's dynamic section.
struct ElfNames {
    // DT_NEEDED: the libraries the dynamic loader opens for it.
    std::vector<std::string> needed;
    // DT_SONAME: the name a library is needed by, whatever its file's name
    // (`libstdc++.so.6` for `libstdc++.so.6.0.33`).
    std::string soname;
    // DT_RUNPATH and DT_RPATH: where the loader looks first for it.
    std::vector<std::string> search;
};

// One program header of an ELF64 file.
struct Segment {
    std::uint64_t type = 0;
    std::uint64_t offset = 0;
    std::uint64_t address = 0;
    std::uint64_t size = 0;
};

// The program headers of the ELF64 little-endian file `all`.
std::vector<Segment> segments_of(std::span<const unsigned char> all) {
    const std::uint64_t headers =
        little_endian(all, offsetof(Elf64_Ehdr, e_phoff), sizeof(Elf64_Off));
    const std::uint64_t count =
        little_endian(all, offsetof(Elf64_Ehdr, e_phnum), sizeof(Elf64_Half));
    const std::uint64_t entry = little_endian(
        all, offsetof(Elf64_Ehdr, e_phentsize), sizeof(Elf64_Half));
    std::vector<Segment> segments;
    segments.reserve(count);
    for (std::uint64_t index = 0; index < count; ++index) {
        const std::uint64_t base = headers + index * entry;
        segments.push_back(
            {.type = little_endian(all, base + offsetof(Elf64_Phdr, p_type),
                                   sizeof(Elf64_Word)),
             .offset = little_endian(all, base + offsetof(Elf64_Phdr, p_offset),
                                     sizeof(Elf64_Off)),
             .address = little_endian(all, base + offsetof(Elf64_Phdr, p_vaddr),
                                      sizeof(Elf64_Addr)),
             .size = little_endian(all, base + offsetof(Elf64_Phdr, p_filesz),
                                   sizeof(Elf64_Xword))});
    }
    return segments;
}

// The file offset of the loaded `address`, if a loaded segment holds it.
std::optional<std::uint64_t> file_offset(std::span<const Segment> segments,
                                         std::uint64_t address) {
    for (const Segment& segment : segments) {
        if (segment.type == PT_LOAD && address >= segment.address &&
            address - segment.address < segment.size) {
            return segment.offset + address - segment.address;
        }
    }
    return std::nullopt;
}

// The text at `offset` in `all`, up to its NUL or PATH_BYTES.
std::string text_at(std::span<const unsigned char> all, std::uint64_t offset) {
    std::string text;
    for (std::uint64_t position = offset;
         position < all.size() && all[position] != 0 &&
         text.size() < PATH_BYTES;
         ++position) {
        text.push_back(static_cast<char>(all[position]));
    }
    return text;
}

// Whether `all` is an ELF64 little-endian file, the form of x86-64 and
// ARM64 alike.
bool elf64_little(std::span<const unsigned char> all) {
    return all.size() >= sizeof(Elf64_Ehdr) && all[EI_MAG0] == ELFMAG0 &&
           all[EI_MAG1] == ELFMAG1 && all[EI_MAG2] == ELFMAG2 &&
           all[EI_MAG3] == ELFMAG3 && all[EI_CLASS] == ELFCLASS64 &&
           all[EI_DATA] == ELFDATA2LSB;
}

// The names of the ELF64 little-endian file at `path`; none if it is no
// such file (a test's view, read the way the loader reads them).
ElfNames elf_names(const fs::path& path) {
    const std::vector<unsigned char> bytes = file_bytes(path);
    const std::span<const unsigned char> all(bytes);
    if (!elf64_little(all)) {
        return {};
    }
    const std::vector<Segment> segments = segments_of(all);
    std::vector<std::uint64_t> needed;
    std::vector<std::uint64_t> search;
    std::optional<std::uint64_t> soname;
    std::optional<std::uint64_t> strings;
    for (const Segment& segment : segments) {
        if (segment.type != PT_DYNAMIC) {
            continue;
        }
        for (std::uint64_t entry = segment.offset;
             entry + sizeof(Elf64_Dyn) <= segment.offset + segment.size;
             entry += sizeof(Elf64_Dyn)) {
            const std::uint64_t tag = little_endian(
                all, entry + offsetof(Elf64_Dyn, d_tag), sizeof(Elf64_Sxword));
            const std::uint64_t value = little_endian(
                all, entry + offsetof(Elf64_Dyn, d_un), sizeof(Elf64_Xword));
            if (tag == DT_NULL) {
                break;
            }
            if (tag == DT_NEEDED) {
                needed.push_back(value);
            } else if (tag == DT_SONAME) {
                soname = value;
            } else if (tag == DT_RUNPATH || tag == DT_RPATH) {
                search.push_back(value);
            } else if (tag == DT_STRTAB) {
                strings = file_offset(segments, value);
            }
        }
    }
    ElfNames out;
    if (!strings.has_value()) {
        return out;
    }
    for (const std::uint64_t name : needed) {
        out.needed.push_back(text_at(all, *strings + name));
    }
    if (soname.has_value()) {
        out.soname = text_at(all, *strings + *soname);
    }
    for (const std::uint64_t entry : search) {
        out.search.push_back(text_at(all, *strings + entry));
    }
    return out;
}

// The loader's cache: where the paths it lists are, each directory as
// written and resolved. The cache's format aside, its paths are its
// absolute NUL-terminated strings.
std::set<fs::path> cache_directories() {
    constexpr unsigned char FIRST_PRINTABLE = 0x21;
    constexpr unsigned char LAST_PRINTABLE = 0x7E;
    const std::vector<unsigned char> bytes = file_bytes("/etc/ld.so.cache");
    std::set<fs::path> out;
    std::string text;
    for (const unsigned char byte : bytes) {
        if (byte >= FIRST_PRINTABLE && byte <= LAST_PRINTABLE) {
            text.push_back(static_cast<char>(byte));
            continue;
        }
        if (byte == 0 && text.starts_with('/')) {
            std::error_code error;
            const fs::path path(text);
            out.insert(fs::weakly_canonical(path.parent_path(), error));
            out.insert(fs::weakly_canonical(path, error).parent_path());
        }
        text.clear();
    }
    return out;
}

// The directories of `executable`'s RUNPATH or RPATH, `$ORIGIN` expanded,
// resolved.
std::set<fs::path> search_directories(const fs::path& executable,
                                      const ElfNames& names) {
    std::set<fs::path> out;
    std::error_code error;
    const std::string origin =
        fs::weakly_canonical(executable, error).parent_path().string();
    for (const std::string& list : names.search) {
        std::size_t start = 0;
        while (start <= list.size()) {
            std::size_t end = list.find(':', start);
            if (end == std::string::npos) {
                end = list.size();
            }
            std::string entry = list.substr(start, end - start);
            for (const std::string_view name : {"$ORIGIN", "${ORIGIN}"}) {
                if (entry.starts_with(name)) {
                    entry.replace(0, name.size(), origin);
                }
            }
            if (!entry.empty()) {
                out.insert(fs::weakly_canonical(entry, error));
            }
            start = end + 1;
        }
    }
    return out;
}

// What a traced program may open (the review of PR 260, S1): a regular
// file under one of `directories`, one of `files`, the loader's cache, or
// a library its loader needs (DT_NEEDED, matched by the library's soname
// or file name, and followed from each library opened) in one of the
// loader's own directories, those of its cache's paths and the program's
// RUNPATH (its delta, N1); and one of `directories` or a directory under
// it, which the zone loader opens to resolve a name beneath (openat2).
// The descriptor is checked, not the path the call named.
class OpenRules {
public:
    OpenRules(const fs::path& executable, std::vector<fs::path> directories,
              std::vector<fs::path> files)
        : directories_(std::move(directories)),
          files_(std::move(files)),
          libraries_(cache_directories()) {
        ElfNames names = elf_names(executable);
        libraries_.merge(search_directories(executable, names));
        add_needed(std::move(names));
    }

    // Why the descriptor `descriptor` that `task` has just opened is a
    // violation, or nothing.
    std::optional<std::string> check(pid_t task, std::uint64_t descriptor) {
        const std::string link = "/proc/" + std::to_string(task) + "/fd/" +
                                 std::to_string(descriptor);
        std::error_code error;
        const fs::path target = fs::read_symlink(link, error);
        struct stat seen {};
        if (error || ::stat(link.c_str(), &seen) != 0) {
            return "an open whose file cannot be seen (descriptor " +
                   std::to_string(descriptor) + ")";
        }
        if (S_ISDIR(seen.st_mode)) {
            for (const fs::path& directory : directories_) {
                if (target == directory || within(target, directory)) {
                    return std::nullopt;
                }
            }
        }
        if (!S_ISREG(seen.st_mode)) {
            return "an open of what is not a regular file: " + target.string();
        }
        for (const fs::path& directory : directories_) {
            if (within(target, directory)) {
                return std::nullopt;
            }
        }
        for (const fs::path& file : files_) {
            if (target == file) {
                return std::nullopt;
            }
        }
        if (target == "/etc/ld.so.cache") {
            return std::nullopt;
        }
        ElfNames names = elf_names(target);
        const bool named =
            needed_.contains(target.filename().string()) ||
            (!names.soname.empty() && needed_.contains(names.soname));
        if (named && libraries_.contains(target.parent_path())) {
            add_needed(std::move(names));
            return std::nullopt;
        }
        return "an open of " + target.string();
    }

private:
    static bool within(const fs::path& file, const fs::path& directory) {
        const auto [end, rest] = std::ranges::mismatch(directory, file);
        return end == directory.end() && rest != file.end();
    }

    void add_needed(ElfNames names) {
        for (std::string& name : names.needed) {
            needed_.insert(std::move(name));
        }
    }

    std::vector<fs::path> directories_;
    std::vector<fs::path> files_;
    // The loader's directories: of its cache's paths and the RUNPATH.
    std::set<fs::path> libraries_;
    std::set<std::string, std::less<>> needed_;
};

// The tracee's address, or a ptrace argument, as the pointer the calls
// take.
void* as_pointer(std::uint64_t value) {
    return std::bit_cast<void*>(static_cast<std::uintptr_t>(value));
}

// ptrace, the one variadic call of the tracer.
long ptrace_call(__ptrace_request request, pid_t pid, void* address,
                 void* data) {
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): ptrace has no other form
    return ::ptrace(request, pid, address, data);
}

// A string of the tracee at `address`, up to PATH_BYTES.
std::string tracee_string(pid_t pid, std::uint64_t address) {
    std::string text;
    std::array<char, TRACEE_CHUNK> chunk{};
    while (text.size() < PATH_BYTES) {
        const iovec local{.iov_base = chunk.data(), .iov_len = chunk.size()};
        const iovec remote{.iov_base = as_pointer(address + text.size()),
                           .iov_len = chunk.size()};
        const ssize_t got = ::process_vm_readv(pid, &local, 1, &remote, 1, 0);
        if (got <= 0) {
            break;
        }
        for (ssize_t index = 0; index < got; ++index) {
            const char byte = chunk.at(static_cast<std::size_t>(index));
            if (byte == '\0') {
                return text;
            }
            text.push_back(byte);
        }
    }
    return text;
}

// The flags an open with these may not have: writing, creating, truncating.
// O_TMPFILE holds O_DIRECTORY's bit, so it is tested whole: a directory
// opened to read is no temporary file.
bool writes(std::uint64_t flags) {
    const auto mode = static_cast<int>(flags) & O_ACCMODE;
    const auto tmpfile = static_cast<std::uint64_t>(O_TMPFILE);
    return mode != O_RDONLY ||
           (flags & static_cast<std::uint64_t>(O_CREAT | O_TRUNC | O_APPEND)) !=
               0 ||
           (flags & tmpfile) == tmpfile;
}

// The six arguments of a system call, as ptrace(2) gives them.
constexpr std::size_t SYSCALL_ARG_COUNT = 6;
using SyscallArgs = std::array<std::uint64_t, SYSCALL_ARG_COUNT>;

// The path and the flags of an open, if the call is one; the flags are
// absent if they cannot be read.
struct OpenCall {
    std::uint64_t path = 0;
    std::optional<std::uint64_t> flags;
};

std::optional<OpenCall> open_call(pid_t task, std::uint64_t number,
                                  const SyscallArgs& args) {
    if (number == SYS_openat) {
        return OpenCall{.path = args[1], .flags = args[2]};
    }
#if defined(SYS_open)
    if (number == SYS_open) {
        return OpenCall{.path = args[0], .flags = args[1]};
    }
#endif
#if defined(SYS_openat2)
    if (number == SYS_openat2) {
        open_how how{};
        const iovec local{.iov_base = &how, .iov_len = sizeof(how)};
        const iovec remote{.iov_base = as_pointer(args[2]),
                           .iov_len = sizeof(how)};
        if (::process_vm_readv(task, &local, 1, &remote, 1, 0) !=
            static_cast<ssize_t>(sizeof(how))) {
            return OpenCall{.path = args[1], .flags = std::nullopt};
        }
        return OpenCall{.path = args[1], .flags = how.flags};
    }
#endif
    return std::nullopt;
}

// Why the call `number` with `args` by `task` is a violation, or nothing.
std::optional<std::string> violation(pid_t task, pid_t traced,
                                     std::uint64_t number,
                                     const SyscallArgs& args, bool after_exec) {
    const std::string call = "call " + std::to_string(number);
    if (task != traced) {
        return call + " by another task " + std::to_string(task);
    }
    if (!allowed_calls().contains(number)) {
        return call + " is not allowed";
    }
    if (number == SYS_execve && after_exec) {
        return std::string("a second execve");
    }
    if ((number == SYS_write || number == SYS_writev) && args[0] != 1 &&
        args[0] != 2) {
        return call + " writes descriptor " + std::to_string(args[0]);
    }
    // Standard input is /dev/null to the check: nothing reads it (the
    // review of PR 260, S1).
    if ((number == SYS_read || number == SYS_pread64) && args[0] == 0) {
        return std::string("a read of standard input");
    }
    if (number == SYS_tgkill && static_cast<pid_t>(args[0]) != traced) {
        return std::string("a signal to another process");
    }
    // One prctl only: the check makes itself non-dumpable (D-418).
    if (number == SYS_prctl && (args[0] != PR_SET_DUMPABLE || args[1] != 0)) {
        return "prctl option " + std::to_string(args[0]);
    }
    if (number == SYS_fcntl) {
        const auto command = static_cast<int>(args[1]);
        if (command != F_GETFL && command != F_GETFD && command != F_SETFD) {
            return "fcntl command " + std::to_string(command);
        }
    }
    const std::optional<OpenCall> open = open_call(task, number, args);
    if (!open.has_value()) {
        return std::nullopt;
    }
    const std::string name = tracee_string(task, open->path);
    if (!open->flags.has_value()) {
        return "an open with flags that cannot be read: " + name;
    }
    if (writes(*open->flags)) {
        return "an open to write " + name;
    }
    // What it opens to read is checked at the call's exit, on the
    // descriptor (OpenRules).
    return std::nullopt;
}

// Whether `number` gives a descriptor of a file named by a path.
bool opens(std::uint64_t number) {
#if defined(SYS_open)
    if (number == SYS_open) {
        return true;
    }
#endif
#if defined(SYS_openat2)
    if (number == SYS_openat2) {
        return true;
    }
#endif
    return number == SYS_openat;
}

// Reads both outputs of the child until they close.
void drain(int out, int err, std::string& output, std::string& error) {
    std::array<pollfd, 2> fds{
        pollfd{.fd = out, .events = POLLIN, .revents = 0},
        pollfd{.fd = err, .events = POLLIN, .revents = 0}};
    std::array<char, READ_CHUNK> buffer{};
    int open_count = 2;
    while (open_count > 0) {
        if (::poll(fds.data(), fds.size(), -1) < 0) {
            if (errno == EINTR) {
                continue;
            }
            return;
        }
        for (std::size_t index = 0; index < fds.size(); ++index) {
            pollfd& one = fds.at(index);
            if (one.fd < 0 || one.revents == 0) {
                continue;
            }
            const ssize_t got = ::read(one.fd, buffer.data(), buffer.size());
            if (got > 0) {
                (index == 0 ? output : error)
                    .append(buffer.data(), static_cast<std::size_t>(got));
            } else if (got == 0 || errno != EINTR) {
                one.fd = -1;
                --open_count;
            }
        }
    }
}

// What the child is given, all made before the fork.
struct ChildSetup {
    // The program, open as stage 7 opens it: the child execs the descriptor,
    // so it needs no access to the program's directory.
    int program = -1;
    char* const* argv = nullptr;
    int input = -1;
    int out = -1;
    int err = -1;
    // The limits of a check child, stage 7's own (`conf::check_limits`).
    conf::CheckLimits limits;
    // The check user it drops to, as stage 7's runner does as root.
    confchild::ChildUser user;
};

// Sets `resource` to `soft` and `hard`.
bool set_limit(int resource, rlim_t soft, rlim_t hard) noexcept {
    const rlimit both{.rlim_cur = soft, .rlim_max = hard};
    return ::setrlimit(resource, &both) == 0;
}

// The limits of 13.1 as stage 7 sets them: each soft equal to hard but the
// CPU limit, whose hard value is one second more (D-418); no data limit
// where stage 7 sets none.
bool set_limits(const conf::CheckLimits& limits) noexcept {
    return set_limit(RLIMIT_FSIZE, limits.file_bytes, limits.file_bytes) &&
           set_limit(RLIMIT_NOFILE, limits.open_files, limits.open_files) &&
           (limits.data_bytes == 0 ||
            set_limit(RLIMIT_DATA, limits.data_bytes, limits.data_bytes)) &&
           set_limit(RLIMIT_CPU, limits.cpu_seconds, limits.cpu_seconds + 1) &&
           set_limit(RLIMIT_NPROC, 1, 1) && set_limit(RLIMIT_CORE, 0, 0);
}

// 13.1 steps 3 and 5: no supplementary group, the check user's gid and uid,
// and no new privileges, so that only the tracer runs as root.
bool drop_to(const confchild::ChildUser& user) noexcept {
    if (::setgroups(0, nullptr) != 0 || ::setgid(user.gid) != 0 ||
        ::setuid(user.uid) != 0) {
        return false;
    }
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): prctl has no other form
    return ::prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) == 0;
}

// The child: the program run under the limits of 13.1 as the check user,
// stopped for the tracer before it execs.
[[noreturn]] void child(const ChildSetup& setup) {
    const int input = setup.input;
    const int out = setup.out;
    const int err = setup.err;
    // NOLINTBEGIN(cppcoreguidelines-pro-type-vararg): open and fcntl have no other form
    const int null = ::open("/dev/null", O_RDONLY | O_CLOEXEC);
    // The file first moved above descriptor 3: dup2 onto the descriptor it
    // already has would leave it close-on-exec, and the program would
    // start without it.
    const int moved =
        input >= 0 ? ::fcntl(input, F_DUPFD_CLOEXEC, MOVED_FD_FLOOR) : -1;
    // NOLINTEND(cppcoreguidelines-pro-type-vararg)
    if (null < 0 || ::dup2(null, 0) != 0 || ::dup2(out, 1) != 1 ||
        ::dup2(err, 2) != 2 ||
        (input >= 0 && (moved < 0 || ::dup2(moved, INPUT_FD) != INPUT_FD))) {
        ::_exit(SETUP_FAILED);
    }
    // The program's descriptor moves above the input, and closes at exec.
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): fcntl has no other form
    const int program = ::fcntl(setup.program, F_DUPFD_CLOEXEC, MOVED_FD_FLOOR);
    if (program < 0) {
        ::_exit(SETUP_FAILED);
    }
    const auto first =
        static_cast<unsigned>(input >= 0 ? INPUT_FD + 1 : INPUT_FD);
    const auto kept = static_cast<unsigned>(program);
    ::close_range(first, kept - 1, 0);
    ::close_range(kept + 1, ~0U, 0);
    if (!set_limits(setup.limits) || !drop_to(setup.user)) {
        ::_exit(SETUP_FAILED);
    }
    if (ptrace_call(PTRACE_TRACEME, 0, nullptr, nullptr) != 0 ||
        ::raise(SIGSTOP) != 0) {
        ::_exit(SETUP_FAILED);
    }
    std::array<char*, 1> environment{nullptr};
    ::execveat(program, "", setup.argv, environment.data(), AT_EMPTY_PATH);
    ::_exit(SETUP_FAILED);
}

// The check user stage 7's runner takes as root: `scada-check` if the
// system has it, nobody otherwise.
confchild::ChildUser check_user() {
    const confchild::SystemUserDirectory users;
    std::string refused;
    const Result<confchild::ChildUser> found =
        confchild::look_up_check_user(users, refused);
    return found.ok()
               ? found.value()
               : confchild::ChildUser{.uid = NOBODY_UID, .gid = NOBODY_GID};
}

// The lines of /proc/<pid>/status that name its users and groups.
std::string credentials_of(pid_t pid) {
    std::ifstream status("/proc/" + std::to_string(pid) + "/status");
    std::string found;
    for (std::string line; std::getline(status, line);) {
        if (line.starts_with("Uid:") || line.starts_with("Gid:") ||
            line.starts_with("Groups:")) {
            found += line + "\n";
        }
    }
    return found;
}

// True if `pid` is not dumpable: the kernel gives the files of its /proc
// directory that not everyone may read, /proc/<pid>/fd among them, to root
// then (`task_dump_owner`), while the check user owns them otherwise. The
// directory /proc/<pid> itself keeps the process's uid either way.
bool non_dumpable(pid_t pid) {
    struct stat info {};
    return ::stat(("/proc/" + std::to_string(pid) + "/fd").c_str(), &info) ==
               0 &&
           info.st_uid == 0;
}

// The tracer's state over one run.
class Tracer {
public:
    Tracer(pid_t pid, TraceResult& result, OpenRules rules)
        : pid_(pid), result_(&result), rules_(std::move(rules)) {}

    // Handles the stop of `stopped` with wait status `status`; the signal
    // to deliver when it resumes.
    int on_stop(pid_t stopped, int status) {
        const int signal = WSTOPSIG(status);
        const int event = status >> EVENT_SHIFT;
        if (!started_ && stopped == pid_ && signal == SIGSTOP) {
            started_ = true;
            // NOLINTNEXTLINE(hicpp-signed-bitwise): the kernel's option bits
            const long options = PTRACE_O_TRACESYSGOOD | PTRACE_O_TRACEEXEC |
                                 PTRACE_O_TRACECLONE | PTRACE_O_TRACEFORK |
                                 PTRACE_O_TRACEVFORK | PTRACE_O_TRACEEXIT |
                                 PTRACE_O_EXITKILL;
            ptrace_call(PTRACE_SETOPTIONS, pid_, nullptr,
                        as_pointer(static_cast<std::uint64_t>(options)));
            return 0;
        }
        if (signal == SYSCALL_STOP) {
            on_call(stopped);
            return 0;
        }
        if (signal == SIGTRAP && event == PTRACE_EVENT_EXEC) {
            if (exec_seen_) {
                result_->violations.emplace_back("a second program");
            }
            exec_seen_ = true;
            if (stopped == pid_) {
                result_->credentials = credentials_of(pid_);
            }
            return 0;
        }
        if (signal == SIGTRAP && event == PTRACE_EVENT_EXIT) {
            // About to end: whether it ran non-dumpable (D-418).
            if (stopped == pid_ && exec_seen_) {
                result_->non_dumpable_at_exit = non_dumpable(pid_);
            }
            return 0;
        }
        if (signal == SIGTRAP && event != 0) {
            // A clone, fork or vfork: a new task is itself a violation.
            result_->violations.emplace_back("a new task");
            return 0;
        }
        return signal == SIGTRAP || signal == SIGSTOP ? 0 : signal;
    }

    [[nodiscard]] bool exec_seen() const { return exec_seen_; }

private:
    void on_call(pid_t stopped) {
        __ptrace_syscall_info info{};
        const long size = ptrace_call(PTRACE_GET_SYSCALL_INFO, stopped,
                                      as_pointer(sizeof(info)), &info);
        if (size <= 0) {
            return;
        }
        if (info.op == PTRACE_SYSCALL_INFO_EXIT) {
            on_exit(stopped, info);
            return;
        }
        if (info.op != PTRACE_SYSCALL_INFO_ENTRY) {
            return;
        }
        if (exec_seen_) {
            ++result_->calls;
        }
        if (!exec_seen_ && stopped == pid_) {
            return;
        }
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-union-access): the kernel's form; `op` says the entry part is the one filled
        const auto& entry = info.entry;
        SyscallArgs args{};
        std::ranges::copy(entry.args, args.begin());
        entered_[stopped] = entry.nr;
        if (const std::optional<std::string> why =
                violation(stopped, pid_, entry.nr, args, exec_seen_)) {
            result_->violations.push_back(*why);
        } else if (entry.nr == SYS_prctl) {
            result_->undumpable = true;
        }
    }

    // The exit of a call: what an open gave is checked on its descriptor.
    void on_exit(pid_t stopped, const __ptrace_syscall_info& info) {
        const auto entered = entered_.find(stopped);
        if (entered == entered_.end()) {
            return;
        }
        const std::uint64_t number = entered->second;
        entered_.erase(entered);
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-union-access): the kernel's form; `op` says the exit part is the one filled
        const auto& exit = info.exit;
        if (!opens(number) || exit.is_error != 0 || exit.rval < 0) {
            return;
        }
        const auto descriptor = static_cast<std::uint64_t>(exit.rval);
        if (const std::optional<std::string> why =
                rules_.check(stopped, descriptor)) {
            result_->violations.push_back(*why);
        } else {
            std::error_code error;
            result_->opened.push_back(
                fs::read_symlink("/proc/" + std::to_string(stopped) + "/fd/" +
                                     std::to_string(descriptor),
                                 error)
                    .string());
        }
    }

    pid_t pid_;
    TraceResult* result_;
    OpenRules rules_;
    // The call each task has entered and not yet left.
    std::map<pid_t, std::uint64_t> entered_;
    bool started_ = false;
    bool exec_seen_ = false;
};

TraceResult trace(const std::vector<std::string>& arguments, int input,
                  OpenRules rules) {
    TraceResult result;
    if (::geteuid() != 0) {
        // Only root may trace a check that made itself non-dumpable (D-418):
        // sudo ctest --preset root.
        result.failure = "the tracer is not root";
        return result;
    }
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): open has no other form
    const Fd program(::open(arguments.front().c_str(), O_RDONLY | O_CLOEXEC));
    if (!program.valid()) {
        result.failure = "the program cannot be opened";
        return result;
    }
    // The argument vector, made before the fork: the child only calls
    // execve with it.
    std::vector<std::string> copies(arguments);
    std::vector<char*> argv;
    argv.reserve(copies.size() + 1);
    for (std::string& argument : copies) {
        argv.push_back(argument.data());
    }
    argv.push_back(nullptr);
    std::array<int, 2> out{-1, -1};
    std::array<int, 2> err{-1, -1};
    if (::pipe2(out.data(), O_CLOEXEC) != 0 ||
        ::pipe2(err.data(), O_CLOEXEC) != 0) {
        result.failure = "no pipes";
        return result;
    }
    const ChildSetup setup{.program = program.get(),
                           .argv = argv.data(),
                           .input = input,
                           .out = out[1],
                           .err = err[1],
                           .limits = conf::check_limits(),
                           .user = check_user()};
    const pid_t pid = ::fork();
    if (pid < 0) {
        result.failure = "no fork";
        return result;
    }
    if (pid == 0) {
        child(setup);
    }
    ::close(out[1]);
    ::close(err[1]);
    std::thread reader(drain, out[0], err[0], std::ref(result.output),
                       std::ref(result.error));
    Tracer tracer(pid, result, std::move(rules));
    for (;;) {
        int status = 0;
        const pid_t stopped = ::waitpid(-1, &status, __WALL);
        if (stopped < 0 && errno == EINTR) {
            continue;
        }
        if (stopped < 0) {
            result.failure = "waitpid failed";
            break;
        }
        if (WIFSTOPPED(status)) {
            const int deliver = tracer.on_stop(stopped, status);
            ptrace_call(PTRACE_SYSCALL, stopped, nullptr,
                        as_pointer(static_cast<std::uint64_t>(deliver)));
            continue;
        }
        // An exit or a death by a signal (no WCONTINUED is asked for).
        if (stopped == pid) {
            result.ran = tracer.exec_seen();
            result.exit_status = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
            if (!tracer.exec_seen()) {
                result.failure = "the program never ran";
            }
            break;
        }
    }
    reader.join();
    ::close(out[0]);
    ::close(err[0]);
    return result;
}

}  // namespace

TraceResult trace_check(const fs::path& executable, std::string_view expanded) {
    std::optional<TempDirectory> temp =
        TempDirectory::create("scada-check-trace-");
    if (!temp.has_value()) {
        TraceResult result;
        result.failure = "no temporary directory";
        return result;
    }
    const fs::path file = temp.value().path() / "drv-test.json";
    std::ofstream(file, std::ios::binary) << expanded;
    fs::permissions(file, fs::perms::owner_read);
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): open has no other form
    const Fd input(::open(file.c_str(), O_RDONLY | O_CLOEXEC));
    if (!input.valid()) {
        TraceResult result;
        result.failure = "the expanded file cannot be opened";
        return result;
    }
    // The zone directory and the file itself, as their descriptors name
    // them (a link resolved).
    std::error_code error;
    const fs::path zones =
        fs::weakly_canonical(std::string(driver::zone_directory()), error);
    OpenRules rules(executable, {zones}, {fs::weakly_canonical(file, error)});
    return trace({executable.string(), "--check"}, input.get(),
                 std::move(rules));
}

TraceResult trace_command(const std::vector<std::string>& arguments) {
    if (arguments.empty()) {
        TraceResult result;
        result.failure = "no program";
        return result;
    }
    return trace(arguments, -1, OpenRules(arguments.front(), {}, {}));
}

}  // namespace scada::test
