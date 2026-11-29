#ifndef SCADA_TAG_ALIVE_FILE_H
#define SCADA_TAG_ALIVE_FILE_H

// The alive file `<retain_dir>/.alive` (docs/contracts/tag-database.md,
// contract 1.2, section 12; decision D-171): for each process, when
// scada-tagd last saw it alive, so that the age a retain age bound judges
// is the time the process was not running. scada-tagd writes it; the
// library reads it at attach. It is outside input to everyone who reads it.
// Private to libscada-tag.
//
// Format version 1, all integers little-endian:
//
//   offset  size  field
//        0     8  magic "SCADAALV" (0x564C414144414353)
//        8     4  format version, 1
//       12     4  entry count, at most MAX_ALIVE_ENTRIES
//       16    16  boot_id of the boot that wrote the file, all zero if not
//                 known
//       32     8  written_time_ns, CLOCK_REALTIME, when the file was written
//       40     8  written_boottime_ns, CLOCK_BOOTTIME
//       48     4  flags: bit 0 CLOCK_SYNCED, the clock was synchronised at
//                 the write
//       52     4  reserved, 0
//       56     -  entries, sorted by process name, byte-wise, each name once
//        -     4  CRC-32 of every byte before it
//
//   entry: name length (1 byte, 1 to 31), flags (1 byte: bit 0
//   CLOCK_SYNCED, the clock was synchronised when the process was seen
//   alive; bit 1 TRIPPED, a `tags` region of an owner of the process held a
//   value restored BAD under an age bound; bit 2 THIS_BOOT, the process was
//   seen alive in the boot that wrote the file), reserved (6 bytes, 0),
//   alive_time_ns (8, CLOCK_REALTIME, not below 0), alive_boottime_ns (8,
//   CLOCK_BOOTTIME, not below 0), boot_id (16: of the boot in which the
//   process was seen alive; all zero with THIS_BOOT, which stands for the
//   boot_id of the header and needs one that is not all zero), the name,
//   then zero bytes to the next multiple of 8.
//
// An entry of the boot of the header is written with THIS_BOOT, never with
// that boot_id spelled out, so that the bytes of a file the decoder accepts
// encode back to the same bytes.

#include "retain_file.h"

#include "scada/common/result.h"
#include "scada/common/status.h"
#include "scada/tag/tag_set.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace scada::tag {

// The name of the alive file in the retain directory. An owner name cannot
// start with ".", so it is no retain file name.
inline constexpr std::string_view ALIVE_FILE_NAME = ".alive";
inline constexpr std::uint64_t ALIVE_MAGIC = 0x564C'4141'4441'4353ULL;
inline constexpr std::uint32_t ALIVE_FORMAT_VERSION = 1;
// One entry for each process a tag set may hold.
inline constexpr std::size_t MAX_ALIVE_ENTRIES = MAX_PROCESSES;
inline constexpr std::size_t MAX_ALIVE_FILE_BYTES = std::size_t{1024} * 1024;
inline constexpr std::size_t ALIVE_HEADER_BYTES = 56;
inline constexpr std::size_t ALIVE_ENTRY_FIXED_BYTES = 40;

inline constexpr std::uint32_t ALIVE_FILE_CLOCK_SYNCED = 1U;
inline constexpr std::uint8_t ALIVE_ENTRY_CLOCK_SYNCED = 1U;
inline constexpr std::uint8_t ALIVE_ENTRY_TRIPPED = 2U;
inline constexpr std::uint8_t ALIVE_ENTRY_THIS_BOOT = 4U;

// When scada-tagd last saw one process alive.
struct AliveEntry {
    std::string process;  // a process name
    // The clocks at the start of the last check that saw the process alive
    // (contract 10.1), as a stamp: its age is the time since then.
    RetainStamp stamp;
    // A `tags` region of an owner of the process held a value restored BAD
    // under an age bound at a later check. The stamp is then frozen at the
    // last check that saw the process alive without it (decision D-171), so
    // that a restart judges the values on an age that is never younger than
    // the time since then.
    bool tripped = false;
    friend bool operator==(const AliveEntry&, const AliveEntry&) = default;
};

// The contents of an alive file.
struct AliveFile {
    // When the file was written: written_time_ns, written_boottime_ns,
    // boot_id and clock_synced as in a retain file.
    RetainStamp written;
    // Sorted by process name, byte-wise, each name once.
    std::vector<AliveEntry> entries;
    friend bool operator==(const AliveFile&, const AliveFile&) = default;
};

// The bytes of `file` in format version 1. INVALID_ARGUMENT if an entry is
// not what the format allows (a name that is no process name, names out of
// order or twice, a time below 0, more than MAX_ALIVE_ENTRIES entries) or a
// time of the header is below 0.
[[nodiscard]] Result<std::vector<std::byte>> encode_alive_file(
    const AliveFile& file, std::string& detail);

// Parses `bytes` with every check of the format. DATA_CORRUPT, with
// `detail` saying what was found, for anything else: a wrong magic,
// version, length, check sum, count, reserved or padding byte, flag, name,
// order or time, an entry with THIS_BOOT under a header without a boot_id,
// an entry with a boot_id beside THIS_BOOT or with the header's boot_id
// spelled out.
[[nodiscard]] Result<AliveFile> decode_alive_file(
    std::span<const std::byte> bytes, std::string& detail);

// Reads and parses the alive file of the retain directory open as `dir_fd`
// with the checks of `read_owned_file` (owned by `tagd_uid`, at most
// MAX_ALIVE_FILE_BYTES). Its codes, and DATA_CORRUPT for a file that fails
// `decode_alive_file`.
[[nodiscard]] Result<AliveFile> read_alive_file(int dir_fd,
                                                std::uint32_t tagd_uid,
                                                std::string& detail);

// Writes `file` as the alive file of the retain directory open as `dir_fd`
// with `write_file_atomically`, through ".tmp.alive.<pid>".
[[nodiscard]] Status write_alive_file(
    int dir_fd, const AliveFile& file, std::string& detail,
    RetainFileOps& ops = system_retain_file_ops());

// The entry of `process` in `file`, or null. `file.entries` is sorted.
[[nodiscard]] const AliveEntry* find_alive(const AliveFile& file,
                                           std::string_view process) noexcept;

// The period of the alive file, in ns (contract 1.2, section 12): while an
// entry moved, the file is handed to the writer at most this often. A
// constant of scada-tagd, not frozen (section 14.1). The age a bound judges
// is at most one period older than the truth.
inline constexpr std::int64_t ALIVE_PERIOD_NS = 60'000'000'000;

// What scada-tagd knows of the alive file it writes (decision D-171): the
// entries it carried from the file it found at start and those of the
// processes it has seen alive since. Not thread-safe; used from the main
// loop of scada-tagd.
class AliveTable {
public:
    // `period_ns` above 0: the time between two writes while an entry
    // moved (ALIVE_PERIOD_NS; tests use less).
    explicit AliveTable(std::int64_t period_ns = ALIVE_PERIOD_NS) noexcept
        : period_ns_(period_ns > 0 ? period_ns : 1) {}

    // Takes the entries of `file`, the one found at start, as they are: each
    // is carried until its process is seen alive, so that the first write
    // does not erase the stamps the processes that restore are about to
    // read.
    void load(const AliveFile& file);

    // Drops the entries of processes `keep` returns false for: those in no
    // watched generation.
    void keep_only(const std::function<bool(std::string_view)>& keep);

    // `process` was seen alive (contract 10.1) at a check that began with
    // the clocks `sample`, with `tripped` as defined for AliveEntry. Not
    // tripped: the entry takes `sample` and loses TRIPPED. Tripped: an entry
    // keeps its stamp and gets TRIPPED, and a process with no entry gets
    // none. An entry that is never seen again keeps its last stamp.
    void see(std::string_view process, const RetainClockSample& sample,
             bool tripped);

    // True if the file should be handed to the writer at `now_mono_ns`: at
    // the first look after start, and then once a period has passed since
    // the last hand-over while an entry moved.
    [[nodiscard]] bool due(std::int64_t now_mono_ns) const noexcept;

    // True if an entry moved since the last hand-over.
    [[nodiscard]] bool moved() const noexcept { return moved_; }

    // The file to write, stamped with `now`.
    [[nodiscard]] AliveFile file(const RetainClockSample& now) const;

    // The file was handed to the writer at `now_mono_ns`.
    void submitted(std::int64_t now_mono_ns) noexcept {
        last_submit_mono_ns_ = now_mono_ns;
        moved_ = false;
    }

    // A write failed: it is tried again a period after the last hand-over.
    void failed() noexcept { moved_ = true; }

    // The entry of `process`, or null.
    [[nodiscard]] const AliveEntry* find(
        std::string_view process) const noexcept;

    [[nodiscard]] std::size_t size() const noexcept { return entries_.size(); }

private:
    std::int64_t period_ns_;
    std::map<std::string, AliveEntry, std::less<>> entries_;
    bool moved_ = false;
    std::optional<std::int64_t> last_submit_mono_ns_;
};

}  // namespace scada::tag

#endif  // SCADA_TAG_ALIVE_FILE_H
