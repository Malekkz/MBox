// What scada-io-counted can find about a minor fault of its scan thread
// (#557); see fault_capture.h.

#include "fault_capture.h"

#include <fcntl.h>
#include <sys/types.h>
#include <time.h>  // NOLINT(modernize-deprecated-headers): clock_gettime is POSIX's, declared here
#include <unistd.h>

#include <algorithm>
#include <array>
#include <bit>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <ios>
#include <ostream>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace scada::io::counted {
namespace {

constexpr std::uint64_t PAGE_BYTES = 4096;
constexpr std::size_t PAGEMAP_ENTRY_BYTES = 8;
constexpr std::uint64_t PRESENT_BIT = std::uint64_t{1} << 63U;
constexpr std::size_t PAGEMAP_CHUNK = 512;  // entries read at once
constexpr std::int64_t NS_PER_S = 1'000'000'000;
constexpr std::int64_t NS_PER_MS = 1'000'000;
// At most this many newly present pages are listed; the rest are counted.
constexpr std::size_t PAGES_LISTED = 32;
// The ticks shown before each tick in which the scan thread faulted.
constexpr std::size_t TICKS_BEFORE = 3;
constexpr int DECIMAL = 10;
constexpr int HEXADECIMAL = 16;

std::int64_t now_ns() {
    timespec now{};
    if (::clock_gettime(CLOCK_MONOTONIC, &now) != 0) {
        return 0;
    }
    return (static_cast<std::int64_t>(now.tv_sec) * NS_PER_S) + now.tv_nsec;
}

// `text` as a number in `base`, whole; false otherwise.
bool parse(std::string_view text, std::uint64_t& value, int base = DECIMAL) {
    if (base == HEXADECIMAL && text.starts_with("0x")) {
        text.remove_prefix(2);
    }
    const char* const end = text.data() + text.size();
    const auto [last, error] = std::from_chars(text.data(), end, value, base);
    return error == std::errc{} && last == end && !text.empty();
}

std::vector<std::string_view> words(std::string_view line) {
    std::vector<std::string_view> found;
    std::size_t position = 0;
    while (position < line.size()) {
        const std::size_t begin = line.find_first_not_of(' ', position);
        if (begin == std::string_view::npos) {
            break;
        }
        const std::size_t end = std::min(line.find(' ', begin), line.size());
        found.push_back(line.substr(begin, end - begin));
        position = end;
    }
    return found;
}

std::string read_file(const std::string& path) {
    const std::ifstream file(path);
    if (!file) {
        return {};
    }
    std::ostringstream text;
    text << file.rdbuf();
    return text.str();
}

// A header line of /proc/self/smaps (the line of /proc/self/maps):
// "start-end perms offset dev inode [path]".
bool parse_header(std::string_view line, Mapping& mapping) {
    const std::vector<std::string_view> fields = words(line);
    constexpr std::size_t HEADER_WORDS = 5;
    if (fields.size() < HEADER_WORDS || fields[0].back() == ':') {
        return false;
    }
    const std::size_t dash = fields[0].find('-');
    if (dash == std::string_view::npos ||
        !parse(fields[0].substr(0, dash), mapping.start, HEXADECIMAL) ||
        !parse(fields[0].substr(dash + 1), mapping.end, HEXADECIMAL) ||
        !parse(fields[2], mapping.offset, HEXADECIMAL)) {
        return false;
    }
    mapping.perms = std::string(fields[1]);
    if (fields.size() > HEADER_WORDS) {
        // The path is the rest of the line, spaces and all.
        const std::size_t begin = line.find(fields[HEADER_WORDS]);
        mapping.path = std::string(line.substr(begin));
    }
    return true;
}

std::vector<Mapping> read_mappings() {
    std::vector<Mapping> mappings;
    std::istringstream lines(read_file("/proc/self/smaps"));
    std::string line;
    while (std::getline(lines, line)) {
        Mapping mapping;
        if (parse_header(line, mapping)) {
            mappings.push_back(std::move(mapping));
            continue;
        }
        const std::vector<std::string_view> fields = words(line);
        if (mappings.empty() || fields.size() < 2) {
            continue;
        }
        if (fields[0] == "Rss:") {
            parse(fields[1], mappings.back().rss_kb);
        } else if (fields[0] == "Locked:") {
            parse(fields[1], mappings.back().locked_kb);
        }
    }
    return mappings;
}

// /proc/self/pagemap, open for reading, closed with the object.
class Pagemap {
public:
    Pagemap()
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): open(2) has no other form
        : descriptor_(::open("/proc/self/pagemap", O_RDONLY | O_CLOEXEC)) {}
    Pagemap(const Pagemap&) = delete;
    Pagemap(Pagemap&&) = delete;
    Pagemap& operator=(const Pagemap&) = delete;
    Pagemap& operator=(Pagemap&&) = delete;
    ~Pagemap() {
        if (descriptor_ >= 0) {
            ::close(descriptor_);
        }
    }

    [[nodiscard]] bool open() const { return descriptor_ >= 0; }

    // Reads `bytes.size()` bytes at `offset`; false on a short read.
    [[nodiscard]] bool read(std::uint64_t offset, std::span<char> bytes) const {
        std::size_t done = 0;
        while (done < bytes.size()) {
            const ssize_t got =
                ::pread(descriptor_, bytes.subspan(done).data(),
                        bytes.size() - done, static_cast<off_t>(offset + done));
            if (got <= 0) {
                return false;
            }
            done += static_cast<std::size_t>(got);
        }
        return true;
    }

private:
    int descriptor_;
};

// Which of the mapping's pages are present. A PROT_NONE reserve is not
// walked, nor is a mapping whose entries cannot be read ([vsyscall]).
void walk(const Pagemap& pagemap, Mapping& mapping) {
    if (mapping.perms.starts_with("---") || mapping.end <= mapping.start) {
        return;
    }
    const std::uint64_t pages = (mapping.end - mapping.start) / PAGE_BYTES;
    mapping.present.assign(pages, false);
    std::array<char, PAGEMAP_CHUNK * PAGEMAP_ENTRY_BYTES> chunk{};
    for (std::uint64_t page = 0; page < pages; page += PAGEMAP_CHUNK) {
        const std::uint64_t count =
            std::min<std::uint64_t>(PAGEMAP_CHUNK, pages - page);
        const std::uint64_t entry = (mapping.start / PAGE_BYTES) + page;
        if (!pagemap.read(
                entry * PAGEMAP_ENTRY_BYTES,
                std::span<char>(chunk).first(count * PAGEMAP_ENTRY_BYTES))) {
            mapping.present.clear();
            return;
        }
        for (std::uint64_t index = 0; index < count; ++index) {
            std::array<char, PAGEMAP_ENTRY_BYTES> bytes{};
            std::copy_n(chunk.begin() + static_cast<std::ptrdiff_t>(
                                            index * PAGEMAP_ENTRY_BYTES),
                        PAGEMAP_ENTRY_BYTES, bytes.begin());
            const auto value = std::bit_cast<std::uint64_t>(bytes);
            mapping.present[page + index] = (value & PRESENT_BIT) != 0;
        }
    }
    mapping.walked = true;
}

// The stack pointer of a thread blocked in a system call, the 8th word of
// its syscall file ("nr arg1..arg6 sp pc"); 0 if it is running or unread.
std::uint64_t thread_sp(int tid) {
    const std::string text =
        read_file("/proc/self/task/" + std::to_string(tid) + "/syscall");
    const std::vector<std::string_view> fields = words(text);
    constexpr std::size_t SP_WORD = 7;
    std::uint64_t stack_pointer = 0;
    if (fields.size() > SP_WORD) {
        std::string_view word = fields[SP_WORD];
        if (word.ends_with('\n')) {
            word.remove_suffix(1);
        }
        parse(word, stack_pointer, HEXADECIMAL);
    }
    return stack_pointer;
}

// The threads whose stack pointer lies in `mapping`, as " (stack of a, b)".
std::string stack_of(const Mapping& mapping, const Snapshot& snapshot) {
    std::string names;
    for (const auto& [name, stack_pointer] : snapshot.thread_stack_pointers) {
        if (mapping.start <= stack_pointer && stack_pointer < mapping.end) {
            names += (names.empty() ? "" : ", ") + name;
        }
    }
    return names.empty() ? std::string() : " (stack of " + names + ")";
}

std::string describe(const Mapping& mapping, const Snapshot& snapshot) {
    std::ostringstream text;
    text << std::hex << "0x" << mapping.start << "-0x" << mapping.end << " "
         << mapping.perms << " +0x" << mapping.offset << std::dec << " "
         << (mapping.path.empty() ? "[anon]" : mapping.path)
         << stack_of(mapping, snapshot);
    return text.str();
}

bool same(const Mapping& left, const Mapping& right) {
    return left.start == right.start && left.end == right.end &&
           left.perms == right.perms && left.offset == right.offset &&
           left.path == right.path;
}

const Mapping* find_same(const std::vector<Mapping>& mappings,
                         const Mapping& wanted) {
    const auto found = std::ranges::find_if(
        mappings,
        [&](const Mapping& mapping) { return same(mapping, wanted); });
    return found == mappings.end() ? nullptr : &*found;
}

const Mapping* containing(const std::vector<Mapping>& mappings,
                          std::uint64_t address) {
    const auto found =
        std::ranges::find_if(mappings, [&](const Mapping& mapping) {
            return mapping.start <= address && address < mapping.end;
        });
    return found == mappings.end() ? nullptr : &*found;
}

std::size_t present_count(const Mapping& mapping) {
    return static_cast<std::size_t>(std::ranges::count(mapping.present, true));
}

// Mappings created, re-created or gone between the snapshots.
bool report_mappings(std::ostream& out, const Snapshot& armed,
                     const Snapshot& reached) {
    bool changed = false;
    for (const Mapping& mapping : reached.mappings) {
        if (find_same(armed.mappings, mapping) == nullptr) {
            out << "minflt-source: mapping new: " << describe(mapping, reached)
                << " rss_kb=" << mapping.rss_kb << "\n";
            changed = true;
        }
    }
    for (const Mapping& mapping : armed.mappings) {
        if (find_same(reached.mappings, mapping) == nullptr) {
            out << "minflt-source: mapping gone: " << describe(mapping, armed)
                << "\n";
            changed = true;
        }
    }
    return changed;
}

// Pages present at `reached` and not at `armed`, in mappings in both, and
// the mappings whose Rss or Locked changed.
bool report_pages(std::ostream& out, const Snapshot& armed,
                  const Snapshot& reached) {
    std::size_t listed = 0;
    std::size_t total = 0;
    for (const Mapping& after : reached.mappings) {
        const Mapping* const before = find_same(armed.mappings, after);
        if (before == nullptr) {
            continue;
        }
        if (before->rss_kb != after.rss_kb ||
            before->locked_kb != after.locked_kb) {
            out << "minflt-source: smaps changed: " << describe(after, armed)
                << " rss_kb=" << before->rss_kb << "->" << after.rss_kb
                << " locked_kb=" << before->locked_kb << "->" << after.locked_kb
                << "\n";
        }
        if (!before->walked || !after.walked ||
            before->present.size() != after.present.size()) {
            continue;
        }
        for (std::size_t page = 0; page < after.present.size(); ++page) {
            if (!after.present[page] || before->present[page]) {
                continue;
            }
            ++total;
            if (listed < PAGES_LISTED) {
                ++listed;
                const std::uint64_t address = after.start + (page * PAGE_BYTES);
                out << "minflt-source: page new: 0x" << std::hex << address
                    << " (mapping offset +0x" << (page * PAGE_BYTES)
                    << ", file offset 0x"
                    << (after.offset + (page * PAGE_BYTES)) << std::dec
                    << ") in " << describe(after, armed) << "\n";
            }
        }
    }
    if (total > listed) {
        out << "minflt-source: page new: " << (total - listed)
            << " more not listed\n";
    }
    return total > 0;
}

void report_stack(std::ostream& out, const Snapshot& armed,
                  const Snapshot& reached) {
    const Mapping* const stack = containing(armed.mappings, armed.scan_sp);
    if (stack == nullptr) {
        out << "minflt-source: io.scan stack: not found (sp 0x" << std::hex
            << armed.scan_sp << std::dec << ")\n";
        return;
    }
    const Mapping* const after = find_same(reached.mappings, *stack);
    out << "minflt-source: io.scan stack: " << describe(*stack, armed)
        << ", sp 0x" << std::hex << armed.scan_sp << std::dec << " at "
        << (stack->end - armed.scan_sp) << " bytes below its top; present "
        << present_count(*stack) << " of " << stack->present.size()
        << " pages when armed, "
        << (after == nullptr ? std::string("gone")
                             : std::to_string(present_count(*after)))
        << " when reached\n";
}

void report_tick(std::ostream& out, const Tick& tick, const Tick* previous,
                 std::int64_t start_ns) {
    out << "minflt-source: tick +" << ((tick.at_ns - start_ns) / NS_PER_MS)
        << "ms cycles=" << tick.cycles << " scan_minflt=" << tick.scan_minflt;
    const std::vector<std::string>& names = vmstat_names();
    for (std::size_t index = 0;
         index < names.size() && index < tick.vmstat.size(); ++index) {
        const std::uint64_t before =
            previous == nullptr || index >= previous->vmstat.size()
                ? tick.vmstat[index]
                : previous->vmstat[index];
        if (tick.vmstat[index] != before) {
            out << " " << names[index] << "+" << (tick.vmstat[index] - before);
        }
    }
    out << "\n";
}

// The ticks around each tick in which the scan thread's faults went up.
void report_ticks(std::ostream& out, const std::vector<Tick>& ticks,
                  std::int64_t start_ns) {
    std::vector<bool> shown(ticks.size(), false);
    for (std::size_t index = 1; index < ticks.size(); ++index) {
        if (ticks[index].scan_minflt == ticks[index - 1].scan_minflt) {
            continue;
        }
        const std::size_t first =
            index > TICKS_BEFORE ? index - TICKS_BEFORE : 0;
        const std::size_t last = std::min(index + 1, ticks.size() - 1);
        for (std::size_t at = first; at <= last; ++at) {
            shown[at] = true;
        }
    }
    for (std::size_t index = 0; index < ticks.size(); ++index) {
        if (shown[index]) {
            report_tick(out, ticks[index],
                        index == 0 ? nullptr : &ticks[index - 1], start_ns);
        }
    }
}

}  // namespace

int find_thread(const std::string& name) {
    std::error_code error;
    for (const auto& entry :
         std::filesystem::directory_iterator("/proc/self/task", error)) {
        std::string comm = read_file(entry.path().string() + "/comm");
        if (comm.ends_with('\n')) {
            comm.pop_back();
        }
        std::uint64_t tid = 0;
        if (comm == name && parse(entry.path().filename().string(), tid)) {
            return static_cast<int>(tid);
        }
    }
    return 0;
}

bool thread_minflt(int tid, std::uint64_t& minflt) {
    const std::string text =
        read_file("/proc/self/task/" + std::to_string(tid) + "/stat");
    // The name, field 2, is in parentheses and may hold spaces: count from
    // the last ')'. minflt is field 10, the 8th after it.
    const std::size_t close = text.rfind(')');
    if (close == std::string::npos) {
        return false;
    }
    const std::vector<std::string_view> fields =
        words(std::string_view(text).substr(close + 1));
    constexpr std::size_t MINFLT_AFTER_NAME = 7;
    return fields.size() > MINFLT_AFTER_NAME &&
           parse(fields[MINFLT_AFTER_NAME], minflt);
}

Snapshot take_snapshot(int scan_tid, std::uint64_t cycles) {
    Snapshot snapshot;
    snapshot.at_ns = now_ns();
    snapshot.cycles = cycles;
    snapshot.scan_sp = thread_sp(scan_tid);
    std::error_code error;
    // "PID/task/TID" of the calling thread.
    const std::filesystem::path self =
        std::filesystem::read_symlink("/proc/thread-self", error);
    for (const auto& entry :
         std::filesystem::directory_iterator("/proc/self/task", error)) {
        std::uint64_t tid = 0;
        if (!parse(entry.path().filename().string(), tid)) {
            continue;
        }
        std::string comm = read_file(entry.path().string() + "/comm");
        if (comm.ends_with('\n')) {
            comm.pop_back();
        }
        // The calling thread is running, so its syscall file has no stack
        // pointer: the address of a local of its stands in.
        const std::uint64_t stack_pointer =
            entry.path().filename() == self.filename()
                ? std::bit_cast<std::uintptr_t>(&tid)
                : thread_sp(static_cast<int>(tid));
        if (stack_pointer != 0) {
            snapshot.thread_stack_pointers.emplace_back(
                comm + "/" + std::to_string(tid), stack_pointer);
        }
    }
    thread_minflt(scan_tid, snapshot.scan_minflt);
    snapshot.mappings = read_mappings();
    const Pagemap pagemap;
    if (pagemap.open()) {
        for (Mapping& mapping : snapshot.mappings) {
            walk(pagemap, mapping);
        }
    }
    snapshot.taken = true;
    return snapshot;
}

const std::vector<std::string>& vmstat_names() {
    static const std::vector<std::string> NAMES = [] {
        std::vector<std::string> kept;
        std::istringstream lines(read_file("/proc/vmstat"));
        std::string line;
        while (std::getline(lines, line)) {
            const std::string name = line.substr(0, line.find(' '));
            if (name == "pgmigrate_success" || name.starts_with("compact_") ||
                name == "thp_collapse_alloc" || name == "thp_split_pmd" ||
                name == "numa_hint_faults") {
                kept.push_back(name);
            }
        }
        return kept;
    }();
    return NAMES;
}

Tick take_tick(int scan_tid, std::uint64_t cycles) {
    Tick tick;
    tick.at_ns = now_ns();
    tick.cycles = cycles;
    thread_minflt(scan_tid, tick.scan_minflt);
    const std::vector<std::string>& names = vmstat_names();
    tick.vmstat.assign(names.size(), 0);
    std::istringstream lines(read_file("/proc/vmstat"));
    std::string line;
    while (std::getline(lines, line)) {
        const std::vector<std::string_view> fields = words(line);
        if (fields.size() < 2) {
            continue;
        }
        const auto found = std::ranges::find(names, fields[0]);
        if (found != names.end()) {
            parse(fields[1],
                  tick.vmstat[static_cast<std::size_t>(found - names.begin())]);
        }
    }
    return tick;
}

std::string kernel_settings() {
    const auto setting = [](const std::string& path) {
        std::string value = read_file(path);
        while (value.ends_with('\n')) {
            value.pop_back();
        }
        return value.empty() ? std::string("unread") : value;
    };
    return "thp_enabled=" +
           setting("/sys/kernel/mm/transparent_hugepage/enabled") +
           " ksm_run=" + setting("/sys/kernel/mm/ksm/run") +
           " numa_balancing=" + setting("/proc/sys/kernel/numa_balancing") +
           " compact_unevictable_allowed=" +
           setting("/proc/sys/vm/compact_unevictable_allowed");
}

void report(std::ostream& out, const Snapshot& armed, const Snapshot& reached,
            const std::vector<Tick>& ticks, std::uint64_t window_first,
            std::uint64_t window_faults) {
    if (!armed.taken || !reached.taken) {
        out << "minflt-source: no snapshot (armed "
            << (armed.taken ? "taken" : "missing") << ", reached "
            << (reached.taken ? "taken" : "missing") << ")\n";
        return;
    }
    out << "minflt-source: window faults " << window_faults
        << "; of them before the armed snapshot (cycle " << armed.cycles << ") "
        << (armed.scan_minflt - window_first)
        << ", which its pages cannot name; reached snapshot at cycle "
        << reached.cycles << ", " << ((reached.at_ns - armed.at_ns) / NS_PER_MS)
        << " ms later; the snapshots hold every thread's pages, the "
           "reporter's own too, and the ticks place the scan thread's\n";
    const bool mappings_changed = report_mappings(out, armed, reached);
    const bool pages_new = report_pages(out, armed, reached);
    report_stack(out, armed, reached);
    if (!mappings_changed && !pages_new) {
        out << "minflt-source: no page became present and no mapping "
               "changed: a page the kernel changed under the process "
               "(migration, huge page collapse); see the ticks\n";
    }
    report_ticks(out, ticks, armed.at_ns);
}

}  // namespace scada::io::counted
