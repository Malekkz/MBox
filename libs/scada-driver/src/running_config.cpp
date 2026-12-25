#include "running_config.h"

#include "scada/common/fd.h"
#include "scada/common/result.h"
#include "scada/common/status.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

#include <fcntl.h>
#include <stdio.h>  // NOLINT(modernize-deprecated-headers): renameat is declared here, not in <cstdio>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

namespace scada::driver::detail {

namespace {

constexpr std::string_view FORMAT_KEY = "scada-io-running ";
constexpr std::string_view FORMAT_VERSION = "1";
constexpr std::string_view ID_KEY = "config_id ";
constexpr std::string_view HASH_KEY = "config_hash ";
constexpr std::string_view GENERATION_KEY = "generation ";
constexpr std::size_t HASH_DIGITS = 64;
constexpr mode_t FILE_MODE = 0640;

bool is_hash(std::string_view text) {
    return text.size() == HASH_DIGITS &&
           std::ranges::all_of(text, [](char digit) {
               return (digit >= '0' && digit <= '9') ||
                      (digit >= 'a' && digit <= 'f');
           });
}

// Takes the next line of `rest`, which must start with `key`, and gives
// what follows the key; nothing when it is not there or has no end.
std::optional<std::string_view> take_line(std::string_view& rest,
                                          std::string_view key) {
    const std::size_t end = rest.find('\n');
    if (end == std::string_view::npos || !rest.starts_with(key)) {
        return std::nullopt;
    }
    const std::string_view line = rest.substr(0, end);
    rest.remove_prefix(end + 1);
    return line.substr(key.size());
}

std::optional<std::uint64_t> number_of(std::string_view text) {
    if (text.empty() || (text.size() > 1 && text.front() == '0')) {
        return std::nullopt;
    }
    std::uint64_t value = 0;
    const char* const last = text.data() + text.size();
    const auto [stop, error] = std::from_chars(text.data(), last, value);
    if (error != std::errc{} || stop != last) {
        return std::nullopt;
    }
    return value;
}

Status failed(int error, std::string_view what, std::string& detail) {
    detail = std::string(what) + ": " +
             std::error_code(error, std::generic_category()).message();
    return {StatusCode::IO_ERROR,
            "the running configuration cannot be recorded"};
}

// Never through a link in its last component.
Fd open_directory(const std::string& path) {
    constexpr int FLAGS = O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC;
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): open has no other form
    return Fd(::open(path.c_str(), FLAGS));
}

int write_all(int file, std::string_view text) {
    while (!text.empty()) {
        const ssize_t written = ::write(file, text.data(), text.size());
        if (written < 0) {
            if (errno == EINTR) {
                continue;
            }
            return errno;
        }
        text.remove_prefix(static_cast<std::size_t>(written));
    }
    return 0;
}

// The temporary file written, synced and renamed over the file.
Status replace_file(int directory, std::string_view text, std::string& detail) {
    const std::string temporary(RUNNING_TEMPORARY_NAME);
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): openat has no other form
    const Fd file(::openat(directory, temporary.c_str(),
                           O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC,
                           FILE_MODE));
    if (!file.valid()) {
        return failed(errno, "cannot create the temporary file", detail);
    }
    // The mode is the format's, whatever the umask left of it.
    if (::fchmod(file.get(), FILE_MODE) != 0) {
        return failed(errno, "cannot set the temporary file's mode", detail);
    }
    if (const int error = write_all(file.get(), text); error != 0) {
        return failed(error, "cannot write the temporary file", detail);
    }
    if (::fsync(file.get()) != 0) {
        return failed(errno, "cannot sync the temporary file", detail);
    }
    if (::renameat(directory, temporary.c_str(), directory,
                   std::string(RUNNING_NAME).c_str()) != 0) {
        return failed(errno, "cannot rename the temporary file", detail);
    }
    return {};
}

bool trusted(const struct stat& about, uid_t owner) {
    return S_ISREG(about.st_mode) && about.st_uid == owner &&
           (about.st_mode & (S_IWGRP | S_IWOTH)) == 0 && about.st_size >= 0 &&
           std::cmp_less_equal(about.st_size, MAX_RUNNING_BYTES);
}

}  // namespace

std::string_view name_of(RunningFailure failure) noexcept {
    switch (failure) {
        case RunningFailure::MISSING:
            return "missing";
        case RunningFailure::VERSION:
            return "version";
        case RunningFailure::REFUSED:
            break;
    }
    return "refused";
}

Result<std::string> running_text(const RunningConfig& config) {
    if (!is_hash(config.config_id) || !is_hash(config.config_hash)) {
        return Status(StatusCode::INVALID_ARGUMENT,
                      "the running configuration's hashes are not valid");
    }
    std::string text;
    text.append(FORMAT_KEY).append(FORMAT_VERSION).append("\n");
    text.append(ID_KEY).append(config.config_id).append("\n");
    text.append(HASH_KEY).append(config.config_hash).append("\n");
    text.append(GENERATION_KEY)
        .append(std::to_string(config.generation))
        .append("\n");
    return text;
}

RunningRead parse_running(std::string_view text) {
    if (text.size() > MAX_RUNNING_BYTES) {
        return RunningFailure::REFUSED;
    }
    const std::optional<std::string_view> version = take_line(text, FORMAT_KEY);
    if (!version.has_value()) {
        return RunningFailure::REFUSED;
    }
    if (*version != FORMAT_VERSION) {
        return number_of(*version).has_value() ? RunningFailure::VERSION
                                               : RunningFailure::REFUSED;
    }
    const std::optional<std::string_view> config_id = take_line(text, ID_KEY);
    const std::optional<std::string_view> hash = take_line(text, HASH_KEY);
    const std::optional<std::string_view> generation =
        take_line(text, GENERATION_KEY);
    if (!config_id.has_value() || !is_hash(*config_id) || !hash.has_value() ||
        !is_hash(*hash) || !generation.has_value() || !text.empty()) {
        return RunningFailure::REFUSED;
    }
    const std::optional<std::uint64_t> number = number_of(*generation);
    if (!number.has_value()) {
        return RunningFailure::REFUSED;
    }
    return RunningConfig{.config_id = std::string(*config_id),
                         .config_hash = std::string(*hash),
                         .generation = *number};
}

Status write_running(const std::string& directory, const RunningConfig& config,
                     std::string& detail) {
    const Result<std::string> text = running_text(config);
    if (!text.ok()) {
        detail = std::string(text.status().message());
        return text.status();
    }
    const Fd dir = open_directory(directory);
    if (!dir.valid()) {
        return failed(errno, "cannot open the runtime directory", detail);
    }
    const std::string temporary(RUNNING_TEMPORARY_NAME);
    // One that a crash left behind.
    if (::unlinkat(dir.get(), temporary.c_str(), 0) != 0 && errno != ENOENT) {
        return failed(errno, "cannot remove an old temporary file", detail);
    }
    Status replaced = replace_file(dir.get(), text.value(), detail);
    if (!replaced.ok()) {
        (void)::unlinkat(dir.get(), temporary.c_str(), 0);
        return replaced;
    }
    if (::fsync(dir.get()) != 0) {
        return failed(errno, "cannot sync the runtime directory", detail);
    }
    return {};
}

RunningRead read_running(const std::string& directory, uid_t owner) {
    const Fd dir = open_directory(directory);
    if (!dir.valid()) {
        return errno == ENOENT ? RunningFailure::MISSING
                               : RunningFailure::REFUSED;
    }
    const std::string name(RUNNING_NAME);
    // O_NONBLOCK: a FIFO in its place must not hold up the stop step.
    constexpr int FLAGS = O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK;
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): openat has no other form
    const Fd file(::openat(dir.get(), name.c_str(), FLAGS));
    if (!file.valid()) {
        return errno == ENOENT ? RunningFailure::MISSING
                               : RunningFailure::REFUSED;
    }
    struct stat about {};
    if (::fstat(file.get(), &about) != 0 || !trusted(about, owner)) {
        return RunningFailure::REFUSED;
    }
    // One byte more than allowed, so that a file that grew is refused.
    std::array<char, MAX_RUNNING_BYTES + 1> buffer{};
    std::size_t length = 0;
    while (length < buffer.size()) {
        const ssize_t got =
            ::read(file.get(), buffer.data() + length, buffer.size() - length);
        if (got < 0 && errno == EINTR) {
            continue;
        }
        if (got < 0) {
            return RunningFailure::REFUSED;
        }
        if (got == 0) {
            break;
        }
        length += static_cast<std::size_t>(got);
    }
    return parse_running(std::string_view(buffer.data(), length));
}

}  // namespace scada::driver::detail
