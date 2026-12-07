#include "refused_record.h"

#include "scada/common/fd.h"
#include "scada/common/json_strings.h"
#include "scada/common/result.h"
#include "scada/common/status.h"

#include <errno.h>  // NOLINT(modernize-deprecated-headers): EDQUOT is POSIX, declared here and not by <cerrno>
#include <fcntl.h>
#include <stdio.h>  // NOLINT(modernize-deprecated-headers): renameat is declared here, not in <cstdio>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstddef>
#include <string>
#include <string_view>
#include <system_error>

namespace scada::tagd {

namespace {

constexpr std::string_view FORMAT = "scada-tagd-refused";
constexpr std::string_view FORMAT_VERSION = "1";
constexpr std::size_t HASH_DIGITS = 64;
constexpr std::size_t MAX_BOOT_ID_BYTES = 64;
constexpr mode_t RECORD_MODE = 0640;
// Printable ASCII, for the boot id.
constexpr char FIRST_PRINTABLE = 0x21;
constexpr char LAST_PRINTABLE = 0x7e;
// UTF-8 lead bytes of sequences of two, three and four bytes.
constexpr unsigned char LEAD_TWO = 0xc0;
constexpr unsigned char LEAD_THREE = 0xe0;
constexpr unsigned char LEAD_FOUR = 0xf0;
constexpr unsigned char LEAD_END = 0xf8;
constexpr unsigned char ASCII_END = 0x80;
constexpr std::size_t MAX_SEQUENCE = 4;
// A control character becomes `?` too, so that no byte of the reason takes
// more than two bytes in the file (`"` and `\\`): 1,024 of them fit 4 KiB.
constexpr unsigned char SPACE = 0x20;
constexpr char DELETE = 0x7f;

std::string error_text(int error) {
    return std::generic_category().message(error);
}

Status io_failure(int error, std::string_view what, std::string& detail) {
    detail = std::string(what) + ": " + error_text(error);
    // NOLINTNEXTLINE(misc-include-cleaner): POSIX declares EDQUOT in <errno.h>, included above
    return {error == ENOSPC || error == EDQUOT || error == ENOMEM
                ? StatusCode::RESOURCE_EXHAUSTED
                : StatusCode::IO_ERROR,
            "the refusal record cannot be written"};
}

bool is_hash(std::string_view text) noexcept {
    return text.size() == HASH_DIGITS &&
           std::ranges::all_of(text, [](char digit) {
               return (digit >= '0' && digit <= '9') ||
                      (digit >= 'a' && digit <= 'f');
           });
}

bool is_printable(std::string_view text) noexcept {
    return !text.empty() && text.size() <= MAX_BOOT_ID_BYTES &&
           std::ranges::all_of(text, [](char byte) {
               return byte >= FIRST_PRINTABLE && byte <= LAST_PRINTABLE;
           });
}

// The length of the UTF-8 sequence that `lead` starts, or 0 if it starts
// none.
std::size_t sequence_length(unsigned char lead) noexcept {
    if (lead < ASCII_END) {
        return 1;
    }
    if (lead < LEAD_TWO) {
        return 0;
    }
    if (lead < LEAD_THREE) {
        return 2;
    }
    if (lead < LEAD_FOUR) {
        return 3;
    }
    return lead < LEAD_END ? MAX_SEQUENCE : 0;
}

// `text` as valid UTF-8 without control characters, each byte that starts
// no valid sequence, and each control character, replaced by `?`, cut to at
// most `bound` bytes between two characters.
std::string fitted(std::string_view text, std::size_t bound) {
    std::string out;
    std::size_t pos = 0;
    while (pos < text.size()) {
        const std::size_t length =
            sequence_length(static_cast<unsigned char>(text[pos]));
        std::string_view character = text.substr(pos, length);
        std::size_t used = length;
        if (length == 0 || character.size() != length ||
            !json::valid_text(character) ||
            (length == 1 && (static_cast<unsigned char>(text[pos]) < SPACE ||
                             text[pos] == DELETE))) {
            character = "?";
            used = 1;
        }
        if (out.size() + character.size() > bound) {
            break;
        }
        out.append(character);
        pos += used;
    }
    return out;
}

// Removes `name` from `dir_fd`; done if it is not there.
bool remove_entry(int dir_fd, std::string_view name, int& error) {
    if (::unlinkat(dir_fd, std::string(name).c_str(), 0) == 0 ||
        errno == ENOENT) {
        return true;
    }
    error = errno;
    return false;
}

// Writes all of `bytes` to `file`.
bool write_all(int file, std::string_view bytes, int& error) {
    while (!bytes.empty()) {
        const ssize_t written = ::write(file, bytes.data(), bytes.size());
        if (written < 0 && errno == EINTR) {
            continue;
        }
        if (written <= 0) {
            error = written < 0 ? errno : EIO;
            return false;
        }
        // In range: write returns at most the size asked for.
        bytes.remove_prefix(static_cast<std::size_t>(written));
    }
    return true;
}

}  // namespace

Result<std::string> refusal_text(const Refusal& refusal) {
    if (!is_hash(refusal.config_hash) || !is_printable(refusal.boot_id) ||
        refusal.time_ms < 0) {
        return Status(StatusCode::INVALID_ARGUMENT,
                      "the refusal record's fields are not valid");
    }
    json::Writer writer;
    writer.begin_object(/*lines=*/true);
    writer.key("format");
    writer.string(FORMAT);
    writer.key("format_version");
    writer.string(FORMAT_VERSION);
    writer.key("config_hash");
    writer.string(refusal.config_hash);
    writer.key("boot_id");
    writer.string(refusal.boot_id);
    writer.key("time_ms");
    writer.string(std::to_string(refusal.time_ms));
    writer.key("reason");
    writer.string(fitted(refusal.reason, MAX_REFUSED_REASON_BYTES));
    writer.end_object();
    Result<std::string> text = writer.finish();
    if (!text.ok()) {
        return text;
    }
    text.value().push_back('\n');
    // The reason's bound keeps the whole below 4 KiB, each of its bytes
    // written as at most two: checked, not assumed.
    if (text.value().size() > MAX_REFUSED_BYTES) {
        return Status(StatusCode::INVALID_ARGUMENT,
                      "the refusal record is larger than its bound");
    }
    return text;
}

Status write_refusal(int dir_fd, const Refusal& refusal, std::string& detail) {
    Result<std::string> text = refusal_text(refusal);
    if (!text.ok()) {
        detail = std::string(text.status().message());
        return text.status();
    }
    const std::string temporary(REFUSED_TEMPORARY_NAME);
    int error = 0;
    if (!remove_entry(dir_fd, temporary, error)) {
        return io_failure(error, "cannot remove " + temporary, detail);
    }
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): openat has no other form
    const Fd file(::openat(dir_fd, temporary.c_str(),
                           O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC,
                           RECORD_MODE));
    if (!file.valid()) {
        return io_failure(errno, "cannot create " + temporary, detail);
    }
    // A failure from here on leaves no temporary file behind.
    const auto undo = [dir_fd, &temporary](Status status) {
        int ignored = 0;
        static_cast<void>(remove_entry(dir_fd, temporary, ignored));
        return status;
    };
    if (::fchmod(file.get(), RECORD_MODE) != 0) {
        return undo(
            io_failure(errno, "cannot set the mode of " + temporary, detail));
    }
    if (!write_all(file.get(), text.value(), error)) {
        return undo(io_failure(error, "cannot write " + temporary, detail));
    }
    if (::renameat(dir_fd, temporary.c_str(), dir_fd,
                   std::string(REFUSED_NAME).c_str()) != 0) {
        return undo(io_failure(errno, "cannot rename " + temporary, detail));
    }
    return {};
}

Status remove_refusal(int dir_fd, std::string& detail) {
    for (const std::string_view name : {REFUSED_NAME, REFUSED_TEMPORARY_NAME}) {
        int error = 0;
        if (!remove_entry(dir_fd, name, error)) {
            detail =
                "cannot remove " + std::string(name) + ": " + error_text(error);
            return {StatusCode::IO_ERROR,
                    "the refusal record cannot be removed"};
        }
    }
    return {};
}

Result<std::string> read_boot_id(const std::string& path, std::string& detail) {
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): open has no other form
    const Fd file(::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW));
    if (!file.valid()) {
        detail = "cannot open " + path + ": " + error_text(errno);
        return Status(StatusCode::IO_ERROR, "this boot's id cannot be read");
    }
    std::array<char, MAX_BOOT_ID_BYTES + 2> buffer{};
    ssize_t got = ::read(file.get(), buffer.data(), buffer.size());
    while (got < 0 && errno == EINTR) {
        got = ::read(file.get(), buffer.data(), buffer.size());
    }
    if (got < 0) {
        detail = "cannot read " + path + ": " + error_text(errno);
        return Status(StatusCode::IO_ERROR, "this boot's id cannot be read");
    }
    // In range: read returns at most the size of the buffer.
    std::string_view text(buffer.data(), static_cast<std::size_t>(got));
    while (!text.empty() && text.back() == '\n') {
        text.remove_suffix(1);
    }
    if (!is_printable(text)) {
        detail = path + " does not hold a boot id";
        return Status(StatusCode::INVALID_ARGUMENT,
                      "this boot's id cannot be read");
    }
    return std::string(text);
}

}  // namespace scada::tagd
