// The IIO bus of the system file system (`scada/io/iio_sysfs.h`; #107
// slice 107-h1, D-403): the system calls the `iio` backend makes, and the
// parse of a `_raw` value. Nothing here decides an outcome; `iio_backend.cpp`
// does.

#include "scada/io/iio_sysfs.h"

#include "scada/common/realtime.h"

#include <fcntl.h>
#include <sys/types.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <new>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace scada::io::iio {

namespace {

// The kernel's name for the bus's devices directory (its sysfs ABI, not a
// distribution's).
constexpr std::string_view SYSTEM_ROOT = "/sys/bus/iio/devices";
constexpr std::string_view DEVICE_PREFIX = "iio:device";
constexpr std::size_t MAX_ATTRIBUTE_NAME = 64;
constexpr std::size_t MAX_ATTRIBUTE_TEXT = 256;
constexpr std::size_t MAX_DIGITS = 16;
constexpr std::uint64_t MAX_MAGNITUDE = std::uint64_t{1} << 53U;
constexpr std::uint64_t DECIMAL = 10;
constexpr int MAX_INTERRUPTED = 3;

// A character of an attribute's name: a differential channel's has a `-`
// (`in_voltage1-voltage2_raw`); none is a `/` or a `.`.
bool letter_or_digit(char each) noexcept {
    return (each >= 'a' && each <= 'z') || (each >= 'A' && each <= 'Z') ||
           (each >= '0' && each <= '9') || each == '_' || each == '-';
}

// The path of `attribute` of `device` under `root`, both names checked.
int path_of(const std::string& root, std::string_view device,
            std::string_view attribute, std::string& path) {
    if (!device_name(device) || !attribute_name(attribute)) {
        return EINVAL;
    }
    path = root;
    path += '/';
    path += device;
    path += '/';
    path += attribute;
    return 0;
}

}  // namespace

bool device_name(std::string_view name) noexcept {
    if (!name.starts_with(DEVICE_PREFIX) ||
        name.size() == DEVICE_PREFIX.size()) {
        return false;
    }
    return std::ranges::all_of(
        name.substr(DEVICE_PREFIX.size()),
        [](char each) { return each >= '0' && each <= '9'; });
}

bool attribute_name(std::string_view name) noexcept {
    if (name.empty() || name.size() > MAX_ATTRIBUTE_NAME) {
        return false;
    }
    return std::ranges::all_of(name, letter_or_digit);
}

SCADA_RT std::optional<double> parse_raw(std::span<const char> text) noexcept {
    const bool negative = !text.empty() && text[0] == '-';
    std::size_t position = negative ? 1U : 0U;
    std::uint64_t magnitude = 0;
    std::size_t digits = 0;
    while (position < text.size() && text[position] >= '0' &&
           text[position] <= '9') {
        if (++digits > MAX_DIGITS) {
            return std::nullopt;
        }
        magnitude = magnitude * DECIMAL +
                    static_cast<std::uint64_t>(text[position] - '0');
        ++position;
    }
    if (digits == 0 || magnitude > MAX_MAGNITUDE) {
        return std::nullopt;
    }
    if (position < text.size() && text[position] == '\n') {
        ++position;
    }
    if (position != text.size()) {
        return std::nullopt;
    }
    const auto value = static_cast<double>(magnitude);
    // `-0` is 0, not the binary64's negative zero.
    return negative && magnitude != 0 ? -value : value;
}

SysfsTree::SysfsTree(std::string root) noexcept : root_(std::move(root)) {}

int SysfsTree::devices(std::vector<std::string>& names) const noexcept {
    try {
        std::error_code error;
        for (std::filesystem::directory_iterator each(root_, error), end;
             !error && each != end; each.increment(error)) {
            std::string name = each->path().filename().string();
            if (device_name(name)) {
                names.push_back(std::move(name));
            }
        }
        return error ? error.value() : 0;
    } catch (const std::bad_alloc&) {
        return ENOMEM;
    }
}

int SysfsTree::read_attribute(std::string_view device,
                              std::string_view attribute,
                              std::string& text) const noexcept {
    int descriptor = -1;
    if (const int opened = open_attribute(device, attribute, descriptor);
        opened != 0) {
        return opened;
    }
    std::array<char, MAX_ATTRIBUTE_TEXT> buffer{};
    std::size_t bytes = 0;
    // A main-thread read, outside the cycle: a few interruptions are read
    // again.
    int error = read_value(descriptor, buffer, bytes);
    for (int again = 0; error == EINTR && again < MAX_INTERRUPTED; ++again) {
        error = read_value(descriptor, buffer, bytes);
    }
    close(descriptor);
    if (error != 0) {
        return error;
    }
    try {
        text.assign(buffer.data(), bytes);
    } catch (const std::bad_alloc&) {
        return ENOMEM;
    }
    return 0;
}

int SysfsTree::open_attribute(std::string_view device,
                              std::string_view attribute,
                              int& descriptor) const noexcept {
    try {
        std::string path;
        if (const int bad = path_of(root_, device, attribute, path); bad != 0) {
            return bad;
        }
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): open has no other form
        const int opened = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
        if (opened < 0) {
            return errno;
        }
        descriptor = opened;
        return 0;
    } catch (const std::bad_alloc&) {
        return ENOMEM;
    }
}

void SysfsTree::close(int descriptor) const noexcept {
    if (descriptor >= 0) {
        (void)::close(descriptor);
    }
}

SCADA_RT int SysfsTree::read_value(int descriptor, std::span<char> buffer,
                                   std::size_t& bytes) const noexcept {
    const ssize_t read = ::pread(descriptor, buffer.data(), buffer.size(), 0);
    if (read < 0) {
        return errno;
    }
    bytes = static_cast<std::size_t>(read);
    return 0;
}

const Sysfs& system_sysfs() noexcept {
    // A process-wide resource (CLAUDE.md, "Code"): the kernel's bus.
    static const SysfsTree SYSTEM{std::string(SYSTEM_ROOT)};
    return SYSTEM;
}

}  // namespace scada::io::iio
