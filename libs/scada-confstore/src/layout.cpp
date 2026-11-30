#include "scada/confstore/layout.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

namespace scada::confstore {

namespace {

constexpr std::size_t MAX_VERSION_DIGITS = 18;
constexpr std::size_t MAX_PROTOCOL_NAME = 10;
constexpr std::string_view TEMPORARY_SUFFIX = ".tmp";
constexpr std::string_view REMOVING_SUFFIX = ".del";
constexpr std::string_view DRIVER_PREFIX = "drv-";
constexpr std::string_view LINK_PREFIX = "versions/";

constexpr std::array<std::string_view, 8> FIXED_PROCESSES = {
    "tagd", "control", "cmd", "alarm", "hist", "api", "audit", "io"};

bool is_digit(char character) noexcept {
    return character >= '0' && character <= '9';
}

}  // namespace

std::optional<VersionNumber> parse_version_number(
    std::string_view text) noexcept {
    if (text.empty() || text.size() > MAX_VERSION_DIGITS ||
        text.front() == '0') {
        return std::nullopt;
    }
    if (!std::ranges::all_of(text, is_digit)) {
        return std::nullopt;
    }
    VersionNumber number = 0;
    const std::from_chars_result parsed =
        std::from_chars(text.data(), text.data() + text.size(), number);
    if (parsed.ec != std::errc{} || number == 0 || number > MAX_VERSION) {
        return std::nullopt;
    }
    return number;
}

VersionEntry classify_version_entry(std::string_view name) noexcept {
    if (const std::optional<VersionNumber> number =
            parse_version_number(name)) {
        return {EntryKind::VERSION, *number};
    }
    for (const auto& [suffix, kind] :
         {std::pair{TEMPORARY_SUFFIX, EntryKind::TEMPORARY},
          std::pair{REMOVING_SUFFIX, EntryKind::REMOVING}}) {
        if (name.ends_with(suffix)) {
            if (const std::optional<VersionNumber> number =
                    parse_version_number(
                        name.substr(0, name.size() - suffix.size()))) {
                return {kind, *number};
            }
        }
    }
    return {};
}

std::string version_name(VersionNumber number) {
    return std::to_string(number);
}

std::string temporary_name(VersionNumber number) {
    return version_name(number) + std::string(TEMPORARY_SUFFIX);
}

std::string removing_name(VersionNumber number) {
    return version_name(number) + std::string(REMOVING_SUFFIX);
}

std::string link_target(VersionNumber number) {
    return std::string(LINK_PREFIX) + version_name(number);
}

std::optional<VersionNumber> parse_link_target(
    std::string_view target) noexcept {
    if (!target.starts_with(LINK_PREFIX)) {
        return std::nullopt;
    }
    return parse_version_number(target.substr(LINK_PREFIX.size()));
}

std::string expanded_file_path(std::string_view process) {
    std::string path(EXPANDED_DIR);
    path += '/';
    path += process;
    path += ".json";
    return path;
}

bool is_protocol_name(std::string_view text) noexcept {
    if (text.empty() || text.size() > MAX_PROTOCOL_NAME) {
        return false;
    }
    return std::ranges::all_of(text, [](char character) {
        return is_digit(character) || (character >= 'a' && character <= 'z');
    });
}

bool is_process_name(std::string_view text) noexcept {
    for (const std::string_view fixed : FIXED_PROCESSES) {
        if (text == fixed) {
            return true;
        }
    }
    // The protocol `io` is run by the process `io`, never `drv-io`
    // (configuration schemas 12.2).
    if (!text.starts_with(DRIVER_PREFIX)) {
        return false;
    }
    const std::string_view protocol = text.substr(DRIVER_PREFIX.size());
    return protocol != "io" && is_protocol_name(protocol);
}

}  // namespace scada::confstore
