#include "retain_file.h"

#include "byte_codec.h"
#include "crc32.h"
#include "interrupted.h"
#include "region_file.h"

#include "scada/common/clock.h"
#include "scada/common/fd.h"
#include "scada/common/result.h"
#include "scada/common/status.h"
#include "scada/tag/handle.h"
#include "scada/tag/tag_set.h"
#include "scada/tag/types.h"

#include <fcntl.h>
#include <stdio.h>  // NOLINT(modernize-deprecated-headers): renameat is declared here, not in <cstdio>
#include <sys/stat.h>
#include <sys/timex.h>
#include <sys/types.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <ctime>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace scada::tag {

namespace {

using codec::put;
using codec::put_text;
using codec::put_zeros;
using codec::Reader;

constexpr std::size_t RECORD_ALIGNMENT = 8;
constexpr mode_t RETAIN_FILE_MODE = 0640;
constexpr mode_t CREATION_MODE = 0600;
constexpr std::size_t READ_CHUNK = std::size_t{64} * 1024;

// Bytes of padding after a name of `length` bytes.
constexpr std::size_t padding_after(std::size_t length) noexcept {
    return (RECORD_ALIGNMENT - (length % RECORD_ALIGNMENT)) % RECORD_ALIGNMENT;
}

// Version 1: the bytes after the name length of a record, all reserved.
constexpr std::size_t RECORD_RESERVED_BYTES_V1 = 6;
// The header bytes of a version.
constexpr std::size_t header_bytes(std::uint32_t version) noexcept {
    return version == RETAIN_FORMAT_VERSION_1 ? RETAIN_HEADER_BYTES_V1
                                              : RETAIN_HEADER_BYTES;
}
// The flags of the header a version knows.
constexpr std::uint32_t known_file_flags(std::uint32_t version) noexcept {
    return version == RETAIN_FORMAT_VERSION_1
               ? RETAIN_FLAG_FINAL
               : RETAIN_FLAG_FINAL | RETAIN_FLAG_CLOCK_SYNCED;
}
// A NUL-terminated literal: read_boot_id opens it without making a string,
// as it may allocate nothing (#331, D-262).
constexpr const char* BOOT_ID_PATH = "/proc/sys/kernel/random/boot_id";
constexpr std::size_t BOOT_ID_TEXT = 36;  // 32 hexadecimal digits, 4 dashes
constexpr unsigned HEX_BASE = 16;
constexpr unsigned HEX_LETTER = 10;

bool retainable(TagType type) noexcept {
    return type == TagType::BOOL || type == TagType::INT64 ||
           type == TagType::UINT64 || type == TagType::FLOAT64;
}

Status corrupt(std::string& detail, std::string what) {
    detail = std::move(what);
    return {StatusCode::DATA_CORRUPT, "the retain file is not valid"};
}

// True if `entry` is ".tmp.<owner>.bin.<digits>" for some owner name, or
// ".tmp.alive.<digits>", the temporary of the alive file.
bool is_retain_temporary(std::string_view entry) noexcept {
    if (is_temporary_name_of(entry, ALIVE_TEMPORARY_STEM)) {
        return true;
    }
    if (!entry.starts_with(TEMPORARY_PREFIX)) {
        return false;
    }
    const std::size_t dot = entry.rfind('.');
    if (dot == std::string_view::npos || dot < TEMPORARY_PREFIX.size()) {
        return false;
    }
    const std::string_view file =
        entry.substr(TEMPORARY_PREFIX.size(), dot - TEMPORARY_PREFIX.size());
    return owner_of_retain_file(file).has_value() &&
           is_temporary_name_of(entry, file);
}

}  // namespace

std::string retain_file_name(std::string_view owner) {
    std::string name(owner);
    name += RETAIN_FILE_SUFFIX;
    return name;
}

std::optional<std::string_view> owner_of_retain_file(
    std::string_view entry) noexcept {
    if (!entry.ends_with(RETAIN_FILE_SUFFIX)) {
        return std::nullopt;
    }
    const std::string_view owner =
        entry.substr(0, entry.size() - RETAIN_FILE_SUFFIX.size());
    if (!is_valid_name(owner, MAX_SHORT_NAME_LENGTH)) {
        return std::nullopt;
    }
    return owner;
}

RetainStamp stamp_of(const RetainFile& file) noexcept {
    return {file.written_time_ns, file.written_boottime_ns, file.boot_id,
            file.clock_synced};
}

namespace {

// True if `value` is what format `version` can hold beyond its type, value
// and name: in version 2 a quality GOOD or UNCERTAIN and flags a retain
// file may hold (decision D-59); in version 1 UNCERTAIN and no flag.
bool quality_fits(const RetainedValue& value, std::uint32_t version) noexcept {
    if (version == RETAIN_FORMAT_VERSION_1) {
        return value.quality == Quality::UNCERTAIN &&
               value.quality_flags == 0 && !value.adopted &&
               !value.source_not_final;
    }
    return (value.quality == Quality::GOOD ||
            value.quality == Quality::UNCERTAIN) &&
           retainable_flags(value.quality_flags) == value.quality_flags &&
           (value.adopted || !value.source_not_final);
}

// The record flags byte of `value`.
std::uint8_t record_flags(const RetainedValue& value) noexcept {
    return static_cast<std::uint8_t>(
        (value.adopted ? RETAIN_RECORD_ADOPTED : 0U) |
        (value.source_not_final ? RETAIN_RECORD_SOURCE_NOT_FINAL : 0U));
}

Result<std::vector<std::byte>> encode(const RetainFile& file,
                                      std::uint32_t version,
                                      std::string& detail) {
    if (file.values.size() > MAX_TAGS_PER_OWNER) {
        detail = "more records than an owner has tags";
        return Status(StatusCode::RESOURCE_EXHAUSTED,
                      "too many retained values");
    }
    const bool old_format = version == RETAIN_FORMAT_VERSION_1;
    if (old_format && (file.written_boottime_ns != 0 || file.clock_synced ||
                       file.boot_id != BootId{})) {
        detail = "a stamp that format version 1 cannot hold";
        return Status(StatusCode::INVALID_ARGUMENT,
                      "the retain file is not valid");
    }
    std::size_t total = header_bytes(version) + RETAIN_CRC_BYTES;
    const RetainedValue* previous = nullptr;
    for (const RetainedValue& value : file.values) {
        if (!is_valid_name(value.name, MAX_TAG_NAME_LENGTH) ||
            !retainable(value.type) ||
            (value.type == TagType::BOOL && value.value > 1) ||
            !quality_fits(value, version)) {
            detail = "a value that a retain file cannot hold";
            return Status(StatusCode::INVALID_ARGUMENT,
                          "the retained value is not valid");
        }
        if (previous != nullptr && !(previous->name < value.name)) {
            detail = "the names are not in order or not unique";
            return Status(StatusCode::INVALID_ARGUMENT,
                          "the retained values are not sorted");
        }
        previous = &value;
        // Bounded: at most MAX_TAGS_PER_OWNER records of at most 152 bytes.
        total += RETAIN_RECORD_FIXED_BYTES + value.name.size() +
                 padding_after(value.name.size());
    }
    if (total > MAX_RETAIN_FILE_BYTES) {
        detail = "the file would take " + std::to_string(total) + " bytes";
        return Status(StatusCode::RESOURCE_EXHAUSTED,
                      "the retain file would be too large");
    }

    std::vector<std::byte> bytes;
    bytes.reserve(total);
    put(bytes, RETAIN_MAGIC);
    put(bytes, version);
    // In range: checked against MAX_TAGS_PER_OWNER above.
    put(bytes, static_cast<std::uint32_t>(file.values.size()));
    put(bytes, file.source.generation);
    put(bytes, static_cast<std::uint64_t>(file.source.created_time_ns));
    put(bytes, static_cast<std::uint64_t>(file.written_time_ns));
    put(bytes, (file.final ? RETAIN_FLAG_FINAL : 0U) |
                   (file.clock_synced ? RETAIN_FLAG_CLOCK_SYNCED : 0U));
    put(bytes, std::uint32_t{0});
    for (const std::uint8_t byte : file.config_hash) {
        put(bytes, byte);
    }
    if (!old_format) {
        for (const std::uint8_t byte : file.boot_id) {
            put(bytes, byte);
        }
        put(bytes, static_cast<std::uint64_t>(file.written_boottime_ns));
    }
    for (const RetainedValue& value : file.values) {
        put(bytes, to_raw(value.type));
        // In range: a tag name is at most 127 bytes.
        put(bytes, static_cast<std::uint8_t>(value.name.size()));
        if (old_format) {
            put_zeros(bytes, RECORD_RESERVED_BYTES_V1);
        } else {
            put(bytes, to_raw(value.quality));
            put(bytes, record_flags(value));
            put(bytes, value.quality_flags);
            put(bytes, std::uint16_t{0});
        }
        put(bytes, value.value);
        put(bytes, static_cast<std::uint64_t>(value.source_time_ns));
        put_text(bytes, value.name);
        put_zeros(bytes, padding_after(value.name.size()));
    }
    put(bytes, crc32(bytes));
    return bytes;
}

}  // namespace

Result<std::vector<std::byte>> encode_retain_file(const RetainFile& file,
                                                  std::string& detail) {
    return encode(file, RETAIN_FORMAT_VERSION, detail);
}

Result<std::vector<std::byte>> encode_retain_file_v1(const RetainFile& file,
                                                     std::string& detail) {
    return encode(file, RETAIN_FORMAT_VERSION_1, detail);
}

namespace {

// The header of a retain file, up to and with the config hash; the record
// count goes to `count`.
Status decode_header(Reader& input, RetainFile& file, std::uint32_t& count,
                     std::string& detail) {
    std::uint64_t magic = 0;
    std::uint32_t version = 0;
    std::uint64_t created = 0;
    std::uint64_t written = 0;
    std::uint32_t flags = 0;
    if (!input.get(magic) || magic != RETAIN_MAGIC) {
        return corrupt(detail, "the magic is not that of a retain file");
    }
    if (!input.get(version) || (version != RETAIN_FORMAT_VERSION &&
                                version != RETAIN_FORMAT_VERSION_1)) {
        return corrupt(detail, "format version " + std::to_string(version) +
                                   " is not known");
    }
    file.version = version;
    if (!input.get(count) || !input.get(file.source.generation) ||
        !input.get(created) || !input.get(written) || !input.get(flags)) {
        return corrupt(detail, "the header is cut off");
    }
    if (!input.skip_zeros(sizeof(std::uint32_t))) {
        return corrupt(detail, "a reserved field is not 0");
    }
    if ((flags & ~known_file_flags(version)) != 0) {
        return corrupt(detail, "an unknown flag is set");
    }
    // Bit patterns of int64_t times, written as such.
    file.source.created_time_ns = static_cast<std::int64_t>(created);
    file.written_time_ns = static_cast<std::int64_t>(written);
    file.final = (flags & RETAIN_FLAG_FINAL) != 0;
    file.clock_synced = (flags & RETAIN_FLAG_CLOCK_SYNCED) != 0;
    for (std::uint8_t& byte : file.config_hash) {
        if (!input.get(byte)) {
            return corrupt(detail, "the file is too short");
        }
    }
    if (version == RETAIN_FORMAT_VERSION_1) {
        return {};
    }
    std::uint64_t boottime = 0;
    for (std::uint8_t& byte : file.boot_id) {
        if (!input.get(byte)) {
            return corrupt(detail, "the file is too short");
        }
    }
    if (!input.get(boottime)) {
        return corrupt(detail, "the file is too short");
    }
    // The bit pattern of an int64_t time, written as such.
    file.written_boottime_ns = static_cast<std::int64_t>(boottime);
    return {};
}

// The six bytes after the name length of a record of `version`: in
// version 2 quality, record flags, quality flags and reserved; in version 1
// reserved.
bool decode_quality(Reader& input, std::uint32_t version, std::uint8_t& quality,
                    std::uint8_t& record, std::uint16_t& flags) noexcept {
    if (version == RETAIN_FORMAT_VERSION_1) {
        quality = to_raw(Quality::UNCERTAIN);
        record = 0;
        flags = 0;
        return input.skip_zeros(RECORD_RESERVED_BYTES_V1);
    }
    return input.get(quality) && input.get(record) && input.get(flags) &&
           input.skip_zeros(sizeof(std::uint16_t));
}

// Record `index` of a file of `version`, which must sort after `previous`
// (null for the first).
Status decode_record(Reader& input, std::uint32_t version, std::uint32_t index,
                     const RetainedValue* previous, RetainedValue& value,
                     std::string& detail) {
    std::uint8_t type = 0;
    std::uint8_t length = 0;
    std::uint8_t quality = 0;
    std::uint8_t record = 0;
    std::uint16_t flags = 0;
    std::uint64_t source_time = 0;
    const std::string which = "record " + std::to_string(index);
    if (!input.get(type) || !input.get(length) ||
        !decode_quality(input, version, quality, record, flags) ||
        !input.get(value.value) || !input.get(source_time) ||
        !input.get_text(length, value.name) ||
        !input.skip_zeros(padding_after(length))) {
        return corrupt(detail,
                       which + " is cut off or has a reserved byte set");
    }
    // Decision D-59: a stored value is GOOD or UNCERTAIN, and its flags are
    // flags that describe a value.
    if (quality != to_raw(Quality::GOOD) &&
        quality != to_raw(Quality::UNCERTAIN)) {
        return corrupt(detail, which + " has a quality that is not valid");
    }
    if (retainable_flags(flags) != flags) {
        return corrupt(detail, which + " has a quality flag that is not valid");
    }
    // SOURCE_NOT_FINAL only with ADOPTED; no other bit (review B3).
    constexpr auto KNOWN_RECORD_FLAGS = static_cast<std::uint8_t>(
        RETAIN_RECORD_ADOPTED | RETAIN_RECORD_SOURCE_NOT_FINAL);
    if ((record & ~KNOWN_RECORD_FLAGS) != 0 ||
        record == RETAIN_RECORD_SOURCE_NOT_FINAL) {
        return corrupt(detail, which + " has record flags that are not valid");
    }
    value.adopted = (record & RETAIN_RECORD_ADOPTED) != 0;
    value.source_not_final = (record & RETAIN_RECORD_SOURCE_NOT_FINAL) != 0;
    value.quality =
        quality == to_raw(Quality::GOOD) ? Quality::GOOD : Quality::UNCERTAIN;
    value.quality_flags = flags;
    const std::optional<TagType> tag_type = tag_type_from_raw(type);
    if (!tag_type.has_value() || !retainable(*tag_type) ||
        (*tag_type == TagType::BOOL && value.value > 1)) {
        return corrupt(detail,
                       which + " has a type or value that is not valid");
    }
    if (!is_valid_name(value.name, MAX_TAG_NAME_LENGTH)) {
        return corrupt(detail, which + " has a name that is no tag name");
    }
    if (previous != nullptr && !(previous->name < value.name)) {
        return corrupt(detail, which + " is out of order or repeated");
    }
    value.type = *tag_type;
    value.source_time_ns = static_cast<std::int64_t>(source_time);
    return {};
}

}  // namespace

Result<RetainFile> decode_retain_file(std::span<const std::byte> bytes,
                                      std::string& detail) {
    if (bytes.size() > MAX_RETAIN_FILE_BYTES) {
        return corrupt(detail, "the file is too large");
    }
    if (bytes.size() < RETAIN_HEADER_BYTES_V1 + RETAIN_CRC_BYTES) {
        return corrupt(detail, "the file is too short");
    }
    const std::size_t body = bytes.size() - RETAIN_CRC_BYTES;
    Reader crc_reader(bytes.subspan(body));
    std::uint32_t stored_crc = 0;
    if (!crc_reader.get(stored_crc) || stored_crc != crc32(bytes.first(body))) {
        return corrupt(detail, "the check sum does not match");
    }

    Reader input(bytes.first(body));
    RetainFile file;
    std::uint32_t count = 0;
    if (Status header = decode_header(input, file, count, detail);
        !header.ok()) {
        return header;
    }
    // Each record takes at least 32 bytes, so the count is checked against
    // the bytes there before anything is reserved for it.
    const std::size_t smallest = RETAIN_RECORD_FIXED_BYTES + RECORD_ALIGNMENT;
    if (count > MAX_TAGS_PER_OWNER ||
        count > (body - input.position()) / smallest) {
        return corrupt(detail, "the record count does not fit the file");
    }
    file.values.reserve(count);
    for (std::uint32_t i = 0; i < count; ++i) {
        RetainedValue value;
        const RetainedValue* previous =
            file.values.empty() ? nullptr : &file.values.back();
        if (Status record =
                decode_record(input, file.version, i, previous, value, detail);
            !record.ok()) {
            return record;
        }
        file.values.push_back(std::move(value));
    }
    if (input.position() != body) {
        return corrupt(detail, "bytes follow the last record");
    }
    return file;
}

namespace {

// The bytes of the open `file`, at most `max_bytes`.
Result<std::vector<std::byte>> read_all(const Fd& file,
                                        const std::string& file_name,
                                        std::size_t size, std::size_t max_bytes,
                                        std::string& detail) {
    std::vector<std::byte> bytes;
    bytes.reserve(size);
    std::vector<std::byte> chunk(READ_CHUNK);
    for (;;) {
        ssize_t got = -1;
        // Again after EINTR, at most INTERRUPTED_ATTEMPTS times (D-249).
        if (const int error = retry_interrupted([&]() noexcept {
                got = ::read(file.get(), chunk.data(), chunk.size());
                return got < 0 ? errno : 0;
            });
            error != 0) {
            detail = "cannot read " + file_name + ": " + errno_text(error);
            return Status(StatusCode::IO_ERROR, "cannot read the file");
        }
        if (got == 0) {
            return bytes;
        }
        // In range: read returns at most the size of the chunk.
        const auto part = std::span<const std::byte>(chunk).first(
            static_cast<std::size_t>(got));
        bytes.insert(bytes.end(), part.begin(), part.end());
        // The file may have grown since fstat.
        if (bytes.size() > max_bytes) {
            return corrupt(detail, file_name + " is too large");
        }
    }
}

// The error of an open of `file_name` that failed with `error`.
Status open_failed(const std::string& file_name, int error,
                   std::string& detail) {
    detail = "cannot open " + file_name + ": " + errno_text(error);
    if (error == ENOENT) {
        return {StatusCode::NOT_FOUND, "there is no such file"};
    }
    if (error == ELOOP) {
        return corrupt(detail, file_name + " is a symbolic link");
    }
    return {StatusCode::IO_ERROR, "cannot open the file"};
}

}  // namespace

Result<std::vector<std::byte>> read_owned_file(
    int dir_fd, std::string_view name, std::uint32_t tagd_uid,
    std::size_t max_bytes, std::string& detail,
    const AfterOwnedOpen& after_open) {
    const std::string file_name(name);
    for (int opens = 1;; ++opens) {
        const Fd file = open_at(dir_fd, file_name,
                                O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
        if (!file.valid()) {
            return open_failed(file_name, errno, detail);
        }
        if (after_open) {
            after_open(dir_fd, file_name);
        }
        struct stat info {};
        if (::fstat(file.get(), &info) != 0) {
            const int error = errno;
            detail = "cannot examine " + file_name + ": " + errno_text(error);
            return Status(StatusCode::IO_ERROR, "cannot examine the file");
        }
        if (!S_ISREG(info.st_mode) || info.st_size < 0 ||
            static_cast<std::uint64_t>(info.st_size) > max_bytes) {
            return corrupt(detail, file_name +
                                       " is not a regular file of at most " +
                                       std::to_string(max_bytes) + " bytes");
        }
        // No name left: scada-tagd renamed a new file over this one after
        // the open, as every write of it ends (section 12). The name holds
        // the newer file; it is opened again (decision D-287, #394).
        if (info.st_nlink == 0) {
            if (opens < MAX_OWNED_FILE_OPENS) {
                continue;
            }
            return corrupt(detail, file_name + " was replaced at each of " +
                                       std::to_string(opens) + " opens");
        }
        // A second name is a hard link someone made; the file may then change
        // under another name (decision D-45).
        if (info.st_nlink != 1) {
            return corrupt(detail, file_name + " has more than one name");
        }
        if (info.st_uid != tagd_uid) {
            detail =
                file_name + " is not owned by user " + std::to_string(tagd_uid);
            return Status(StatusCode::PERMISSION_DENIED,
                          "the file has the wrong owner");
        }
        // In range: at most `max_bytes`, checked above.
        return read_all(file, file_name, static_cast<std::size_t>(info.st_size),
                        max_bytes, detail);
    }
}

Result<RetainFile> read_retain_file(int dir_fd, std::string_view name,
                                    std::uint32_t tagd_uid,
                                    std::string& detail) {
    const Result<std::vector<std::byte>> bytes =
        read_owned_file(dir_fd, name, tagd_uid, MAX_RETAIN_FILE_BYTES, detail);
    if (!bytes.ok()) {
        return bytes.status();
    }
    Result<RetainFile> decoded = decode_retain_file(bytes.value(), detail);
    if (!decoded.ok()) {
        detail = std::string(name) + ": " + detail;
    }
    return decoded;
}

namespace {

class SystemWriteFile final : public RetainWriteFile {
public:
    explicit SystemWriteFile(Fd file) noexcept : file_(std::move(file)) {}

    int set_mode(mode_t mode) noexcept override {
        return ::fchmod(file_.get(), mode) == 0 ? 0 : errno;
    }

    int write(std::span<const std::byte> bytes,
              std::size_t& written) noexcept override {
        const ssize_t done = ::write(file_.get(), bytes.data(), bytes.size());
        if (done < 0) {
            written = 0;
            return errno;
        }
        // In range: write returns at most the size asked for.
        written = static_cast<std::size_t>(done);
        return 0;
    }

    int sync() noexcept override {
        return ::fsync(file_.get()) == 0 ? 0 : errno;
    }

private:
    Fd file_;
};

class SystemFileOps final : public RetainFileOps {
public:
    int create(int dir_fd, const std::string& name,
               std::unique_ptr<RetainWriteFile>& out) override {
        Fd file = open_at(dir_fd, name,
                          O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC,
                          CREATION_MODE);
        if (!file.valid()) {
            return errno;
        }
        out = std::make_unique<SystemWriteFile>(std::move(file));
        return 0;
    }

    int rename(int dir_fd, const std::string& from,
               const std::string& target) noexcept override {
        return ::renameat(dir_fd, from.c_str(), dir_fd, target.c_str()) == 0
                   ? 0
                   : errno;
    }

    int sync_directory(int dir_fd) noexcept override {
        return ::fsync(dir_fd) == 0 ? 0 : errno;
    }

    int unlink(int dir_fd, const std::string& name) noexcept override {
        return ::unlinkat(dir_fd, name.c_str(), 0) == 0 ? 0 : errno;
    }
};

}  // namespace

RetainClockSample RetainFileOps::clock_now() noexcept {
    return retain_clock_now();
}

RetainFileOps& system_retain_file_ops() noexcept {
    // One stateless object for the process; it holds nothing that changes.
    static SystemFileOps
        ops;  // NOLINT(cppcoreguidelines-avoid-non-const-global-variables): stateless; the interface needs a non-const object
    return ops;
}

Status write_retain_file(int dir_fd, std::string_view owner,
                         const RetainFile& file, std::string& detail,
                         RetainFileOps& ops) {
    Result<std::vector<std::byte>> bytes = encode_retain_file(file, detail);
    if (!bytes.ok()) {
        return bytes.status();
    }
    const std::string name = retain_file_name(owner);
    return write_file_atomically(dir_fd, name, temporary_name(name, ::getpid()),
                                 bytes.value(), detail, ops);
}

Status write_file_atomically(int dir_fd, const std::string& name,
                             const std::string& temporary,
                             std::span<const std::byte> bytes,
                             std::string& detail, RetainFileOps& ops) {
    // A temporary file of this process id is one this process left.
    static_cast<void>(ops.unlink(dir_fd, temporary));
    std::unique_ptr<RetainWriteFile> out;
    if (const int error = ops.create(dir_fd, temporary, out); error != 0) {
        detail = "cannot create " + temporary + ": " + errno_text(error);
        return {error == ENOSPC ? StatusCode::RESOURCE_EXHAUSTED
                                : StatusCode::IO_ERROR,
                "cannot create a retain file"};
    }
    const auto fail = [&](std::string_view what, int error) {
        detail = std::string(what) + " " + temporary + ": " + errno_text(error);
        out.reset();
        static_cast<void>(ops.unlink(dir_fd, temporary));
        return Status(error == ENOSPC ? StatusCode::RESOURCE_EXHAUSTED
                                      : StatusCode::IO_ERROR,
                      "cannot write a retain file");
    };
    // The mode is set explicitly: the creation mode was reduced by the umask.
    if (const int error = out->set_mode(RETAIN_FILE_MODE); error != 0) {
        return fail("cannot set the mode of", error);
    }
    std::span<const std::byte> left(bytes);
    while (!left.empty()) {
        std::size_t written = 0;
        // Again after EINTR, at most INTERRUPTED_ATTEMPTS times for each
        // part (D-249); a final EINTR fails the write like any error.
        const int error = retry_interrupted([&]() noexcept {
            written = 0;
            return out->write(left, written);
        });
        if (error != 0 || written == 0 || written > left.size()) {
            return fail("cannot write", error != 0 ? error : EIO);
        }
        left = left.subspan(written);
    }
    // Without it a power loss can leave an empty or damaged file under the
    // real name once the rename is on disk.
    if (const int error = out->sync(); error != 0) {
        return fail("cannot flush", error);
    }
    if (const int error = ops.rename(dir_fd, temporary, name); error != 0) {
        return fail("cannot rename", error);
    }
    out.reset();
    // Without it the old file can come back after a power loss.
    if (const int error = ops.sync_directory(dir_fd); error != 0) {
        detail = "cannot flush the retain directory: " + errno_text(error);
        return {StatusCode::IO_ERROR, "cannot flush the retain directory"};
    }
    return {};
}

std::size_t remove_retain_temporaries(int dir_fd) noexcept {
    std::string ignored;
    const Result<std::vector<std::string>> entries =
        list_directory(dir_fd, ignored);
    if (!entries.ok()) {
        return 0;
    }
    std::size_t removed = 0;
    for (const std::string& entry : entries.value()) {
        struct stat info {};
        if (is_retain_temporary(entry) &&
            ::fstatat(dir_fd, entry.c_str(), &info, AT_SYMLINK_NOFOLLOW) == 0 &&
            info.st_uid == ::geteuid() &&
            ::unlinkat(dir_fd, entry.c_str(), 0) == 0) {
            ++removed;
        }
    }
    return removed;
}

namespace {

// The value of hexadecimal digit `digit`, or nothing.
std::optional<std::uint8_t> hex_digit(char digit) noexcept {
    if (digit >= '0' && digit <= '9') {
        return static_cast<std::uint8_t>(digit - '0');
    }
    if (digit >= 'a' && digit <= 'f') {
        return static_cast<std::uint8_t>(static_cast<unsigned>(digit - 'a') +
                                         HEX_LETTER);
    }
    return std::nullopt;
}

// The boot_id of this boot, or all zero if it cannot be read. The kernel
// writes it as 36 characters: 32 lower-case hexadecimal digits and 4 dashes.
BootId read_boot_id() noexcept {
    BootId boot{};
    const Fd file =
        open_at(AT_FDCWD, BOOT_ID_PATH, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (!file.valid()) {
        return {};
    }
    std::array<char, BOOT_ID_TEXT + 1> text{};
    ssize_t got = -1;
    // Again after EINTR, at most INTERRUPTED_ATTEMPTS times (D-249); past
    // that the boot_id reads as unknown, as for any failed read.
    if (retry_interrupted([&]() noexcept {
            got = ::read(file.get(), text.data(), text.size());
            return got < 0 ? errno : 0;
        }) != 0 ||
        got < static_cast<ssize_t>(BOOT_ID_TEXT)) {
        return {};
    }
    std::size_t nibble = 0;
    for (std::size_t i = 0; i < BOOT_ID_TEXT; ++i) {
        const char character = text.at(i);
        if (character == '-') {
            continue;
        }
        const std::optional<std::uint8_t> digit = hex_digit(character);
        if (!digit.has_value() || nibble >= 2 * boot.size()) {
            return {};
        }
        std::uint8_t& byte = boot.at(nibble / 2);
        byte = static_cast<std::uint8_t>(byte * HEX_BASE + *digit);
        ++nibble;
    }
    return nibble == 2 * boot.size() ? boot : BootId{};
}

// CLOCK_BOOTTIME in ns, or nothing.
std::optional<std::int64_t> boottime_now() noexcept {
    timespec now{};
    // NOLINTNEXTLINE(misc-include-cleaner): POSIX name, provided by <ctime>
    if (::clock_gettime(CLOCK_BOOTTIME, &now) != 0) {
        return std::nullopt;
    }
    return static_cast<std::int64_t>(now.tv_sec) * NANOSECONDS_PER_SECOND +
           static_cast<std::int64_t>(now.tv_nsec);
}

// True if adjtimex(2) with modes 0 reports the clock synchronised.
bool clock_synchronised() noexcept {
    timex state{};
    state.modes = 0;
    const int result = ::adjtimex(&state);
    return result >= 0 && result != TIME_ERROR &&
           (static_cast<unsigned>(state.status) &
            static_cast<unsigned>(STA_UNSYNC)) == 0;
}

}  // namespace

RetainClockSample retain_clock_now() noexcept {
    RetainClockSample sample;
    sample.clock_synced = clock_synchronised();
    sample.realtime_ns = realtime_ns();
    const std::optional<std::int64_t> boottime = boottime_now();
    if (boottime.has_value()) {
        sample.boottime_ns = *boottime;
        sample.boot_id = read_boot_id();
    }
    return sample;
}

std::optional<std::int64_t> retained_age_ns(
    const RetainStamp& stamp, const RetainClockSample& now) noexcept {
    const bool same_boot =
        stamp.boot_id != BootId{} && stamp.boot_id == now.boot_id;
    // Both clocks are read from files, which are outside input: a
    // difference that would overflow is no age.
    const auto difference =
        [](std::int64_t later,
           std::int64_t earlier) -> std::optional<std::int64_t> {
        if (earlier < 0 || later < earlier) {
            return std::nullopt;
        }
        return later - earlier;
    };
    if (same_boot) {
        return difference(now.boottime_ns, stamp.written_boottime_ns);
    }
    if (stamp.clock_synced && now.clock_synced) {
        return difference(now.realtime_ns, stamp.written_time_ns);
    }
    return std::nullopt;
}

bool provably_later(const RetainStamp& later,
                    const RetainStamp& earlier) noexcept {
    // Both stamps come from files, which are outside input: a negative time
    // proves nothing, and the difference is taken without overflow.
    if (later.boot_id != BootId{} && later.boot_id == earlier.boot_id) {
        return earlier.written_boottime_ns >= 0 &&
               later.written_boottime_ns > earlier.written_boottime_ns;
    }
    if (!later.clock_synced || !earlier.clock_synced ||
        earlier.written_time_ns < 0 ||
        later.written_time_ns <= earlier.written_time_ns) {
        return false;
    }
    return later.written_time_ns - earlier.written_time_ns >
           CROSS_BOOT_MARGIN_NS;
}

RetainStamp oldest_stamp(std::span<const RetainStamp> stamps) noexcept {
    RetainStamp oldest = stamps.front();
    bool one_boot = oldest.boot_id != BootId{};
    for (const RetainStamp& stamp : stamps.subspan(1)) {
        one_boot = one_boot && stamp.boot_id == oldest.boot_id;
        oldest.written_time_ns =
            std::min(oldest.written_time_ns, stamp.written_time_ns);
        oldest.written_boottime_ns =
            std::min(oldest.written_boottime_ns, stamp.written_boottime_ns);
        oldest.clock_synced = oldest.clock_synced && stamp.clock_synced;
    }
    if (!one_boot) {
        oldest.boot_id = {};
        oldest.written_boottime_ns = 0;
    }
    return oldest;
}

const RetainedValue* find_retained(const RetainFile& file,
                                   std::string_view name) noexcept {
    const auto found = std::ranges::lower_bound(
        file.values, name, std::less<>{},
        [](const RetainedValue& value) -> std::string_view {
            return value.name;
        });
    return found != file.values.end() && found->name == name ? &*found
                                                             : nullptr;
}

namespace {

// A file a value of a wanted tag may come from.
struct CandidateFile {
    std::string name;
    RetainStamp stamp;
    bool final = false;
};

// One file's value of one wanted tag; its name and type are the wanted
// ones.
struct Candidate {
    std::uint64_t value = 0;
    std::int64_t source_time_ns = 0;
    std::uint16_t file = 0;  // index into the files
    std::uint16_t quality_flags = 0;
    Quality quality = Quality::UNCERTAIN;
    bool adopted = false;
    bool source_not_final = false;
};

// How many values of other owners' files are kept for `wanted` tags at
// most: four for each, many more than a tag that moves has files after the
// purge of decision D-279. A look that would keep more is incomplete.
std::size_t candidate_bound(std::size_t wanted) noexcept {
    constexpr std::size_t PER_TAG = 4;
    return PER_TAG * wanted;
}

// What one owner's look has found so far (decision D-279): its own file's
// values and, by tag, the values of other owners' files.
struct OwnerLook {
    std::string own_name;
    std::span<const WantedValue> wanted;
    std::vector<std::optional<Candidate>> own_of_tag;
    std::vector<std::vector<Candidate>> of_tag;
    std::optional<std::uint16_t> own_file;  // index into the files
    std::size_t kept = 0;                   // values of other files kept
    std::size_t others = 0;                 // other owners' files looked at
    bool stopped = false;                   // takes no more other files
    // What the file being read is to this look.
    enum class Role : std::uint8_t { NONE, OWN, OTHER } role = Role::NONE;
    LoadedValues loaded;
};

// One wanted tag of one look.
struct Want {
    OwnerLook* look = nullptr;
    std::size_t tag = 0;  // index into its wanted tags
};

// Every wanted tag of every look, by name: each record of a file is looked
// up once, whatever the number of looks (decision D-279, the single pass).
using WantIndex = std::unordered_map<std::string_view, std::vector<Want>>;

Candidate candidate_of(const RetainedValue& value, std::uint16_t index) {
    return {value.value,           value.source_time_ns, index,
            value.quality_flags,   value.quality,        value.adopted,
            value.source_not_final};
}

// Takes each record of `file`, the files' entry `index`, for the looks
// that want it: as their own file's value, or as another owner's, where
// past `candidate_bound` a look is incomplete and takes no more.
void distribute(const RetainFile& file, std::uint16_t index,
                const WantIndex& wants) {
    for (const RetainedValue& value : file.values) {
        const auto found = wants.find(value.name);
        if (found == wants.end()) {
            continue;
        }
        for (const Want& want : found->second) {
            OwnerLook& look = *want.look;
            if (look.role == OwnerLook::Role::NONE ||
                value.type != look.wanted[want.tag].type) {
                continue;
            }
            if (look.role == OwnerLook::Role::OWN) {
                look.own_of_tag[want.tag] = candidate_of(value, index);
                continue;
            }
            if (look.stopped) {
                continue;
            }
            if (look.kept >= candidate_bound(look.wanted.size())) {
                look.loaded.complete = false;
                look.stopped = true;
                continue;
            }
            look.of_tag[want.tag].push_back(candidate_of(value, index));
            ++look.kept;
        }
    }
}

// True if two retained values of one tag differ in what a restore gives.
bool differs(const Candidate& one, const Candidate& other) noexcept {
    return one.value != other.value || one.quality != other.quality ||
           one.quality_flags != other.quality_flags;
}

// True if `pick` is provably later than every value of `all` that differs
// from it (decision D-279).
bool proven(const Candidate& pick, std::span<const Candidate> all,
            std::span<const CandidateFile> files) noexcept {
    return std::ranges::all_of(all, [&](const Candidate& other) {
        return !differs(pick, other) ||
               provably_later(files[pick.file].stamp, files[other.file].stamp);
    });
}

// The value of one tag that is provably later than every value that
// differs from it, if any: the last one that proved later than the one
// before, checked against all; failing that, each in turn.
const Candidate* provably_latest(std::span<const Candidate> all,
                                 std::span<const CandidateFile> files) {
    const Candidate* last = &all.front();
    for (const Candidate& other : all) {
        if (differs(other, *last) &&
            provably_later(files[other.file].stamp, files[last->file].stamp)) {
            last = &other;
        }
    }
    if (proven(*last, all, files)) {
        return last;
    }
    for (const Candidate& each : all) {
        if (proven(each, all, files)) {
            return &each;
        }
    }
    return nullptr;
}

// Where no value is provably latest (decision D-279): the own file's, which
// is first if there is one; without one, the newest written time, a tie to
// the first file by name.
const Candidate& fallback(std::span<const Candidate> all,
                          std::span<const CandidateFile> files, bool own) {
    const Candidate* pick = &all.front();
    if (own) {
        return *pick;
    }
    for (const Candidate& other : all) {
        if (files[other.file].stamp.written_time_ns >
            files[pick->file].stamp.written_time_ns) {
            pick = &other;
        }
    }
    return *pick;
}

RetainedValue retained(const WantedValue& wanted, const Candidate& from) {
    return {.name = std::string(wanted.name),
            .type = wanted.type,
            .value = from.value,
            .source_time_ns = from.source_time_ns,
            .quality = from.quality,
            .quality_flags = from.quality_flags,
            .adopted = from.adopted,
            .source_not_final = from.source_not_final};
}

// Takes for wanted tag `tag` of `look` the value of `all`, which is not
// empty and starts with the own file's value if `own`, by the precedence of
// decision D-279, and records an ambiguous choice.
void choose(OwnerLook& look, std::size_t tag, std::span<const Candidate> all,
            std::span<const CandidateFile> files, bool own) {
    const WantedValue& wanted = look.wanted[tag];
    LoadedValues& loaded = look.loaded;
    const Candidate* pick = provably_latest(all, files);
    const bool ambiguous = pick == nullptr;
    if (ambiguous) {
        pick = &fallback(all, files, own);
    }
    const CandidateFile& file = files[pick->file];
    loaded.values[tag] = retained(wanted, *pick);
    loaded.sources[tag] = {pick->file == look.own_file, file.final, file.stamp};
    if (!ambiguous) {
        return;
    }
    // The first value, by file, that differs and is not provably earlier.
    for (const Candidate& other : all) {
        const CandidateFile& rival = files[other.file];
        if (differs(*pick, other) && !provably_later(file.stamp, rival.stamp)) {
            loaded.ambiguous.push_back(
                {retained(wanted, *pick), retained(wanted, other), file.stamp,
                 rival.stamp, file.name, rival.name, tag});
            return;
        }
    }
}

// Chooses each wanted tag of `look` that some file holds.
void choose_all(OwnerLook& look, std::span<const CandidateFile> files) {
    std::vector<Candidate> all;
    for (std::size_t tag = 0; tag < look.wanted.size(); ++tag) {
        all.clear();
        const std::optional<Candidate>& own = look.own_of_tag[tag];
        if (own.has_value()) {
            all.push_back(*own);
        }
        all.insert(all.end(), look.of_tag[tag].begin(), look.of_tag[tag].end());
        if (!all.empty()) {
            choose(look, tag, all, files, own.has_value());
        }
    }
}

// Reads `name` once for the looks that need it, `as_own` of them as their
// own file, the others as another owner's file.
void read_for(int dir_fd, std::uint32_t tagd_uid, const std::string& name,
              std::span<OwnerLook* const> as_own,
              std::span<OwnerLook* const> as_other, const WantIndex& wants,
              std::vector<CandidateFile>& files, std::size_t& files_read) {
    std::string detail;
    Result<RetainFile> file = read_retain_file(dir_fd, name, tagd_uid, detail);
    if (file.ok() || file.status().code() != StatusCode::NOT_FOUND) {
        ++files_read;  // a file found, valid or not
    }
    if (!file.ok()) {
        if (file.status().code() != StatusCode::NOT_FOUND) {
            // Review D1 of #93: a file that could not be read may hold the
            // value (an open failing with EMFILE or EIO, a damaged file):
            // the look did not see everything.
            for (OwnerLook* look : as_own) {
                look->loaded.complete = false;
                look->loaded.rejected.push_back({name, detail});
            }
            for (OwnerLook* look : as_other) {
                look->loaded.complete = false;
                look->loaded.rejected.push_back({name, detail});
            }
        }
        return;
    }
    // At most MAX_OWNERS + 1 files and each owner's own: fits 16 bits.
    const auto index = static_cast<std::uint16_t>(files.size());
    for (OwnerLook* look : as_own) {
        look->role = OwnerLook::Role::OWN;
        look->own_file = index;
        look->loaded.own = file.value();
    }
    for (OwnerLook* look : as_other) {
        look->role = OwnerLook::Role::OTHER;
    }
    distribute(file.value(), index, wants);
    for (OwnerLook* look : as_own) {
        look->role = OwnerLook::Role::NONE;
    }
    for (OwnerLook* look : as_other) {
        look->role = OwnerLook::Role::NONE;
    }
    files.push_back({name, stamp_of(file.value()), file.value().final});
}

// One look per request, with its lists sized.
std::vector<OwnerLook> start_looks(std::span<const OwnerWanted> owners) {
    std::vector<OwnerLook> looks(owners.size());
    for (std::size_t index = 0; index < owners.size(); ++index) {
        OwnerLook& look = looks[index];
        look.own_name = retain_file_name(owners[index].owner);
        look.wanted = owners[index].wanted;
        look.own_of_tag.resize(look.wanted.size());
        look.of_tag.resize(look.wanted.size());
        look.loaded.values.resize(look.wanted.size());
        look.loaded.sources.resize(look.wanted.size());
        // Decision D-279: other owners' files are read also for a tag the
        // own file holds, since one may be provably later.
        look.stopped = look.wanted.empty();
    }
    return looks;
}

using ByOwnName = std::map<std::string, std::vector<OwnerLook*>, std::less<>>;

// What the file `entry` is to each look: its own, another owner's it still
// takes, or nothing (past MAX_OWNERS other files the look is incomplete).
void sort_looks(const std::string& entry, std::vector<OwnerLook>& looks,
                const ByOwnName& by_own_name, std::vector<OwnerLook*>& as_own,
                std::vector<OwnerLook*>& as_other) {
    as_own.clear();
    as_other.clear();
    const auto own = by_own_name.find(entry);
    for (OwnerLook& look : looks) {
        if (own != by_own_name.end() &&
            std::ranges::find(own->second, &look) != own->second.end()) {
            as_own.push_back(&look);
        } else if (!look.stopped && ++look.others > MAX_OWNERS) {
            look.loaded.complete = false;
            look.stopped = true;
        } else if (!look.stopped) {
            as_other.push_back(&look);
        }
    }
}

// The files of `names` (sorted) in the order of their names, so that a tie
// is broken by the name and not by the order of the directory; each read
// once, for every look that needs it. A look takes at most MAX_OWNERS other
// files, each within MAX_RETAIN_FILE_BYTES, and keeps only the wanted
// values.
void read_listed(int dir_fd, std::uint32_t tagd_uid,
                 std::span<const std::string> names,
                 std::vector<OwnerLook>& looks, const ByOwnName& by_own_name,
                 const WantIndex& wants, std::vector<CandidateFile>& files,
                 std::size_t& files_read) {
    std::vector<OwnerLook*> as_own;
    std::vector<OwnerLook*> as_other;
    for (const std::string& entry : names) {
        if (!owner_of_retain_file(entry).has_value()) {
            continue;
        }
        sort_looks(entry, looks, by_own_name, as_own, as_other);
        if (!as_own.empty() || !as_other.empty()) {
            read_for(dir_fd, tagd_uid, entry, as_own, as_other, wants, files,
                     files_read);
        }
    }
}

}  // namespace

LoadedMany load_retained_many(int dir_fd, std::uint32_t tagd_uid,
                              std::span<const OwnerWanted> owners) {
    std::vector<OwnerLook> looks = start_looks(owners);
    ByOwnName by_own_name;
    WantIndex wants;
    for (OwnerLook& look : looks) {
        by_own_name[look.own_name].push_back(&look);
        for (std::size_t tag = 0; tag < look.wanted.size(); ++tag) {
            wants[look.wanted[tag].name].push_back({&look, tag});
        }
    }
    LoadedMany many;
    std::vector<CandidateFile> files;
    std::string detail;
    bool listed_all = true;
    Result<std::vector<std::string>> entries =
        list_directory(dir_fd, detail, listed_all);
    // Without every name, a value may be in a file not looked at.
    const bool complete = entries.ok() && listed_all;
    std::vector<std::string> names;
    if (entries.ok()) {
        names = std::move(entries).value();
        std::ranges::sort(names);
    }
    for (OwnerLook& look : looks) {
        look.loaded.complete = complete;
    }
    read_listed(dir_fd, tagd_uid, names, looks, by_own_name, wants, files,
                many.files_read);
    // An own file the listing did not give (it could not be listed, or the
    // file came after it): read by its name.
    for (auto& [name, own_looks] : by_own_name) {
        if (!own_looks.front()->own_file.has_value() &&
            !std::ranges::binary_search(names, name)) {
            read_for(dir_fd, tagd_uid, name, own_looks, {}, wants, files,
                     many.files_read);
        }
    }
    many.owners.reserve(looks.size());
    for (OwnerLook& look : looks) {
        choose_all(look, files);
        many.owners.push_back(std::move(look.loaded));
    }
    return many;
}

LoadedValues load_retained(int dir_fd, std::uint32_t tagd_uid,
                           std::string_view owner,
                           std::span<const WantedValue> wanted) {
    const OwnerWanted one{owner, wanted};
    return std::move(load_retained_many(dir_fd, tagd_uid, std::span(&one, 1))
                         .owners.front());
}

}  // namespace scada::tag
