#ifndef SCADA_IO_SRC_GPIO_UAPI_H
#define SCADA_IO_SRC_GPIO_UAPI_H

// Access to the C structures of the GPIO character device, version 2
// (<linux/gpio.h>; #107 slice 107-g, D-345): their fixed arrays through
// std::span, their names as text, and the one union of a line attribute,
// whose member is chosen by the attribute's `id`. Internal to libscada-io:
// the `gpio` backend and its tests' kernel model.

#if SCADA_IO_GPIO_V2

#include <linux/gpio.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

namespace scada::io::gpio {

// The uapi's limits as constants of one type (macros and enumerators).
inline constexpr std::size_t MAX_NAME = GPIO_MAX_NAME_SIZE;  // with the NUL
inline constexpr std::size_t MAX_LINES = GPIO_V2_LINES_MAX;
inline constexpr std::size_t MAX_ATTRIBUTES = GPIO_V2_LINE_NUM_ATTRS_MAX;

// A NUL-terminated name field.
inline std::string_view name_of(
    std::span<const char, MAX_NAME> field) noexcept {
    const auto end = std::find(field.begin(), field.end(), '\0');
    return {field.data(), static_cast<std::size_t>(end - field.begin())};
}

// Writes `text` into a name field, cut to fit, with its NUL.
inline void set_name(std::span<char, MAX_NAME> field,
                     std::string_view text) noexcept {
    const std::size_t size = std::min(text.size(), field.size() - 1);
    std::copy_n(text.begin(), size, field.begin());
    field[size] = '\0';
}

inline std::span<std::uint32_t, MAX_LINES> offsets(
    gpio_v2_line_request& request) noexcept {
    return request.offsets;
}

inline std::span<const std::uint32_t, MAX_LINES> offsets(
    const gpio_v2_line_request& request) noexcept {
    return request.offsets;
}

inline std::span<gpio_v2_line_config_attribute, MAX_ATTRIBUTES> attributes(
    gpio_v2_line_config& config) noexcept {
    return config.attrs;
}

inline std::span<const gpio_v2_line_config_attribute, MAX_ATTRIBUTES>
attributes(const gpio_v2_line_config& config) noexcept {
    return config.attrs;
}

// The union of a line attribute: `flags` for GPIO_V2_LINE_ATTR_ID_FLAGS,
// `debounce_period_us` for GPIO_V2_LINE_ATTR_ID_DEBOUNCE, `values` for
// GPIO_V2_LINE_ATTR_ID_OUTPUT_VALUES, as `id` says.
inline std::uint64_t flags_of(
    const gpio_v2_line_attribute& attribute) noexcept {
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-union-access): the uapi's union, chosen by `id`
    return attribute.flags;
}

inline std::uint32_t debounce_of(
    const gpio_v2_line_attribute& attribute) noexcept {
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-union-access): the uapi's union, chosen by `id`
    return attribute.debounce_period_us;
}

// GPIO_V2_LINE_ATTR_ID_OUTPUT_VALUES: a bit per line of the request.
inline std::uint64_t output_values_of(
    const gpio_v2_line_attribute& attribute) noexcept {
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-union-access): the uapi's union, chosen by `id`
    return attribute.values;
}

inline void set_flags(gpio_v2_line_attribute& attribute,
                      std::uint64_t flags) noexcept {
    attribute.id = GPIO_V2_LINE_ATTR_ID_FLAGS;
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-union-access): the uapi's union, chosen by `id`
    attribute.flags = flags;
}

inline void set_debounce(gpio_v2_line_attribute& attribute,
                         std::uint32_t period_us) noexcept {
    attribute.id = GPIO_V2_LINE_ATTR_ID_DEBOUNCE;
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-union-access): the uapi's union, chosen by `id`
    attribute.debounce_period_us = period_us;
}

inline void set_output_values(gpio_v2_line_attribute& attribute,
                              std::uint64_t values) noexcept {
    attribute.id = GPIO_V2_LINE_ATTR_ID_OUTPUT_VALUES;
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-union-access): the uapi's union, chosen by `id`
    attribute.values = values;
}

}  // namespace scada::io::gpio

#endif  // SCADA_IO_GPIO_V2

#endif  // SCADA_IO_SRC_GPIO_UAPI_H
