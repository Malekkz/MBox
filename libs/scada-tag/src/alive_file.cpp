#include "alive_file.h"

#include "byte_codec.h"
#include "crc32.h"
#include "region_file.h"
#include "retain_file.h"

#include "scada/common/result.h"
#include "scada/common/status.h"
#include "scada/tag/tag_set.h"

#include <unistd.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace scada::tag {

namespace {

using codec::put;
using codec::put_text;
using codec::put_zeros;
using codec::Reader;

constexpr std::size_t ENTRY_ALIGNMENT = 8;
constexpr std::size_t ENTRY_RESERVED_BYTES = 6;
constexpr std::uint8_t KNOWN_ENTRY_FLAGS =
    ALIVE_ENTRY_CLOCK_SYNCED | ALIVE_ENTRY_TRIPPED | ALIVE_ENTRY_THIS_BOOT;

constexpr std::size_t padding_after(std::size_t length) noexcept {
    return (ENTRY_ALIGNMENT - (length % ENTRY_ALIGNMENT)) % ENTRY_ALIGNMENT;
}

Status corrupt(std::string& detail, std::string what) {
    detail = std::move(what);
    return {StatusCode::DATA_CORRUPT, "the alive file is not valid"};
}

Status invalid(std::string& detail, std::string what) {
    detail = std::move(what);
    return {StatusCode::INVALID_ARGUMENT, "the alive file cannot hold this"};
}

bool is_process_name(std::string_view name) noexcept {
    return is_valid_name(name, MAX_SHORT_NAME_LENGTH);
}

void put_boot_id(std::vector<std::byte>& out, const BootId& boot) {
    for (const std::uint8_t byte : boot) {
        out.push_back(static_cast<std::byte>(byte));
    }
}

bool get_boot_id(Reader& input, BootId& boot) noexcept {
    for (std::uint8_t& byte : boot) {
        if (!input.get(byte)) {
            return false;
        }
    }
    return true;
}

// Reads an int64 stored as its two's complement; false for a value below 0
// or too few bytes.
bool get_time(Reader& input, std::int64_t& time) noexcept {
    std::uint64_t raw = 0;
    if (!input.get(raw) ||
        raw > static_cast<std::uint64_t>(
                  std::numeric_limits<std::int64_t>::max())) {
        return false;
    }
    time = static_cast<std::int64_t>(raw);
    return true;
}

Status check_entries(const AliveFile& file, std::string& detail) {
    if (file.entries.size() > MAX_ALIVE_ENTRIES) {
        return invalid(
            detail,
            "more than " + std::to_string(MAX_ALIVE_ENTRIES) + " entries");
    }
    if (file.written.written_time_ns < 0 ||
        file.written.written_boottime_ns < 0) {
        return invalid(detail, "a time of the header is below 0");
    }
    const AliveEntry* previous = nullptr;
    for (const AliveEntry& entry : file.entries) {
        if (!is_process_name(entry.process)) {
            return invalid(detail, "an entry has no process name");
        }
        if (previous != nullptr && !(previous->process < entry.process)) {
            return invalid(
                detail, "entry " + entry.process + " is out of order or twice");
        }
        if (entry.stamp.written_time_ns < 0 ||
            entry.stamp.written_boottime_ns < 0) {
            return invalid(detail,
                           "a time of entry " + entry.process + " is below 0");
        }
        previous = &entry;
    }
    return {};
}

}  // namespace

Result<std::vector<std::byte>> encode_alive_file(const AliveFile& file,
                                                 std::string& detail) {
    if (Status checked = check_entries(file, detail); !checked.ok()) {
        return checked;
    }
    std::vector<std::byte> out;
    put(out, ALIVE_MAGIC);
    put(out, ALIVE_FORMAT_VERSION);
    // In range: at most MAX_ALIVE_ENTRIES, checked above.
    put(out, static_cast<std::uint32_t>(file.entries.size()));
    put_boot_id(out, file.written.boot_id);
    put(out, static_cast<std::uint64_t>(file.written.written_time_ns));
    put(out, static_cast<std::uint64_t>(file.written.written_boottime_ns));
    put(out,
        file.written.clock_synced ? ALIVE_FILE_CLOCK_SYNCED : std::uint32_t{0});
    put_zeros(out, sizeof(std::uint32_t));
    const bool header_boot = file.written.boot_id != BootId{};
    for (const AliveEntry& entry : file.entries) {
        const bool this_boot =
            header_boot && entry.stamp.boot_id == file.written.boot_id;
        std::uint8_t flags = 0;
        if (entry.stamp.clock_synced) {
            flags |= ALIVE_ENTRY_CLOCK_SYNCED;
        }
        if (entry.tripped) {
            flags |= ALIVE_ENTRY_TRIPPED;
        }
        if (this_boot) {
            flags |= ALIVE_ENTRY_THIS_BOOT;
        }
        // In range: a process name has 1 to 31 bytes, checked above.
        put(out, static_cast<std::uint8_t>(entry.process.size()));
        put(out, flags);
        put_zeros(out, ENTRY_RESERVED_BYTES);
        put(out, static_cast<std::uint64_t>(entry.stamp.written_time_ns));
        put(out, static_cast<std::uint64_t>(entry.stamp.written_boottime_ns));
        put_boot_id(out, this_boot ? BootId{} : entry.stamp.boot_id);
        put_text(out, entry.process);
        put_zeros(out, padding_after(entry.process.size()));
    }
    put(out, crc32(out));
    return out;
}

namespace {

Status decode_header(Reader& input, AliveFile& file, std::uint32_t& count,
                     std::string& detail) {
    std::uint64_t magic = 0;
    std::uint32_t version = 0;
    std::uint32_t flags = 0;
    if (!input.get(magic) || magic != ALIVE_MAGIC) {
        return corrupt(detail, "the magic is not that of an alive file");
    }
    if (!input.get(version) || version != ALIVE_FORMAT_VERSION) {
        return corrupt(detail, "the format version is not " +
                                   std::to_string(ALIVE_FORMAT_VERSION));
    }
    if (!input.get(count)) {
        return corrupt(detail, "the header is cut short");
    }
    if (!get_boot_id(input, file.written.boot_id) ||
        !get_time(input, file.written.written_time_ns) ||
        !get_time(input, file.written.written_boottime_ns)) {
        return corrupt(detail, "a time of the header is below 0");
    }
    if (!input.get(flags) || (flags & ~ALIVE_FILE_CLOCK_SYNCED) != 0) {
        return corrupt(detail, "the header has an unknown flag");
    }
    file.written.clock_synced = (flags & ALIVE_FILE_CLOCK_SYNCED) != 0;
    if (!input.skip_zeros(sizeof(std::uint32_t))) {
        return corrupt(detail, "the reserved field of the header is not 0");
    }
    return {};
}

Status decode_entry(Reader& input, const AliveFile& file, std::uint32_t index,
                    AliveEntry& entry, std::string& detail) {
    const std::string where = "entry " + std::to_string(index);
    std::uint8_t length = 0;
    std::uint8_t flags = 0;
    if (!input.get(length) || !input.get(flags)) {
        return corrupt(detail, where + " is cut short");
    }
    if ((flags & ~KNOWN_ENTRY_FLAGS) != 0) {
        return corrupt(detail, where + " has an unknown flag");
    }
    if (!input.skip_zeros(ENTRY_RESERVED_BYTES)) {
        return corrupt(detail, where + " has a reserved byte that is not 0");
    }
    if (!get_time(input, entry.stamp.written_time_ns) ||
        !get_time(input, entry.stamp.written_boottime_ns)) {
        return corrupt(detail, where + " has a time below 0");
    }
    BootId boot{};
    if (!get_boot_id(input, boot)) {
        return corrupt(detail, where + " is cut short");
    }
    const bool this_boot = (flags & ALIVE_ENTRY_THIS_BOOT) != 0;
    if (this_boot) {
        if (file.written.boot_id == BootId{}) {
            return corrupt(detail, where +
                                       " is of the boot of the file, which "
                                       "has no boot_id");
        }
        if (boot != BootId{}) {
            return corrupt(detail, where + " has a boot_id beside THIS_BOOT");
        }
        boot = file.written.boot_id;
    } else if (boot != BootId{} && boot == file.written.boot_id) {
        return corrupt(detail, where + " spells out the boot_id of the header");
    }
    entry.stamp.boot_id = boot;
    entry.stamp.clock_synced = (flags & ALIVE_ENTRY_CLOCK_SYNCED) != 0;
    entry.tripped = (flags & ALIVE_ENTRY_TRIPPED) != 0;
    if (!input.get_text(length, entry.process) ||
        !is_process_name(entry.process)) {
        return corrupt(detail, where + " has no process name");
    }
    if (!input.skip_zeros(padding_after(length))) {
        return corrupt(detail, where + " has padding that is not 0");
    }
    return {};
}

}  // namespace

Result<AliveFile> decode_alive_file(std::span<const std::byte> bytes,
                                    std::string& detail) {
    if (bytes.size() > MAX_ALIVE_FILE_BYTES) {
        return corrupt(detail, "the file is too large");
    }
    if (bytes.size() < ALIVE_HEADER_BYTES + sizeof(std::uint32_t)) {
        return corrupt(detail, "the file is too short");
    }
    const std::size_t body = bytes.size() - sizeof(std::uint32_t);
    Reader crc_reader(bytes.subspan(body));
    std::uint32_t stored_crc = 0;
    if (!crc_reader.get(stored_crc) || stored_crc != crc32(bytes.first(body))) {
        return corrupt(detail, "the check sum does not match");
    }
    Reader input(bytes.first(body));
    AliveFile file;
    std::uint32_t count = 0;
    if (Status header = decode_header(input, file, count, detail);
        !header.ok()) {
        return header;
    }
    // Each entry takes at least 48 bytes: the count is checked against the
    // bytes there before anything is reserved for it.
    const std::size_t smallest = ALIVE_ENTRY_FIXED_BYTES + ENTRY_ALIGNMENT;
    if (count > MAX_ALIVE_ENTRIES ||
        count > (body - input.position()) / smallest) {
        return corrupt(detail, "the entry count does not fit the file");
    }
    file.entries.reserve(count);
    for (std::uint32_t i = 0; i < count; ++i) {
        AliveEntry entry;
        if (Status decoded = decode_entry(input, file, i, entry, detail);
            !decoded.ok()) {
            return decoded;
        }
        if (!file.entries.empty() &&
            !(file.entries.back().process < entry.process)) {
            return corrupt(detail, "entry " + std::to_string(i) +
                                       " is out of order or twice");
        }
        file.entries.push_back(std::move(entry));
    }
    if (input.position() != body) {
        return corrupt(detail, "bytes follow the last entry");
    }
    return file;
}

Result<AliveFile> read_alive_file(int dir_fd, std::uint32_t tagd_uid,
                                  std::string& detail) {
    const Result<std::vector<std::byte>> bytes = read_owned_file(
        dir_fd, ALIVE_FILE_NAME, tagd_uid, MAX_ALIVE_FILE_BYTES, detail);
    if (!bytes.ok()) {
        return bytes.status();
    }
    Result<AliveFile> decoded = decode_alive_file(bytes.value(), detail);
    if (!decoded.ok()) {
        detail = std::string(ALIVE_FILE_NAME) + ": " + detail;
    }
    return decoded;
}

Status write_alive_file(int dir_fd, const AliveFile& file, std::string& detail,
                        RetainFileOps& ops) {
    const Result<std::vector<std::byte>> bytes =
        encode_alive_file(file, detail);
    if (!bytes.ok()) {
        return bytes.status();
    }
    return write_file_atomically(
        dir_fd, std::string(ALIVE_FILE_NAME),
        temporary_name(ALIVE_TEMPORARY_STEM, ::getpid()), bytes.value(), detail,
        ops);
}

const AliveEntry* find_alive(const AliveFile& file,
                             std::string_view process) noexcept {
    const auto found = std::ranges::lower_bound(
        file.entries, process, std::less<>{},
        [](const AliveEntry& entry) -> std::string_view {
            return entry.process;
        });
    return found != file.entries.end() && found->process == process ? &*found
                                                                    : nullptr;
}

void AliveTable::load(const AliveFile& file) {
    entries_.clear();
    for (const AliveEntry& entry : file.entries) {
        entries_.insert_or_assign(entry.process, entry);
    }
}

void AliveTable::keep_only(const std::function<bool(std::string_view)>& keep) {
    const std::size_t dropped = std::erase_if(
        entries_, [&keep](const auto& entry) { return !keep(entry.first); });
    moved_ = moved_ || dropped != 0;
}

void AliveTable::see(std::string_view process, const RetainClockSample& sample,
                     bool tripped) {
    const auto known = entries_.find(process);
    if (tripped) {
        // Decision D-171: a TRIPPED entry keeps its last stamp of a sight
        // without TRIPPED, so that the age judged later is never younger
        // than the time since the process last held no value restored BAD.
        // A process seen only TRIPPED gets no entry: its values are judged
        // on the age of their file.
        if (known != entries_.end() && !known->second.tripped) {
            known->second.tripped = true;
            moved_ = true;
        }
        return;
    }
    AliveEntry entry;
    entry.process = std::string(process);
    entry.stamp = {.written_time_ns = sample.realtime_ns,
                   .written_boottime_ns = sample.boottime_ns,
                   .boot_id = sample.boot_id,
                   .clock_synced = sample.clock_synced};
    if (known != entries_.end()) {
        if (known->second == entry) {
            return;
        }
        known->second = std::move(entry);
    } else {
        entries_.emplace(entry.process, std::move(entry));
    }
    moved_ = true;
}

bool AliveTable::due(std::int64_t now_mono_ns) const noexcept {
    if (!last_submit_mono_ns_.has_value()) {
        return true;
    }
    return moved_ && now_mono_ns - *last_submit_mono_ns_ >= period_ns_;
}

AliveFile AliveTable::file(const RetainClockSample& now) const {
    AliveFile file;
    file.written = {.written_time_ns = now.realtime_ns,
                    .written_boottime_ns = now.boottime_ns,
                    .boot_id = now.boot_id,
                    .clock_synced = now.clock_synced};
    file.entries.reserve(entries_.size());
    for (const auto& [name, entry] : entries_) {
        file.entries.push_back(entry);
    }
    return file;
}

const AliveEntry* AliveTable::find(std::string_view process) const noexcept {
    const auto found = entries_.find(process);
    return found != entries_.end() ? &found->second : nullptr;
}

}  // namespace scada::tag
